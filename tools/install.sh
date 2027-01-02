#!/usr/bin/env bash
# Anolis Runtime — Standalone Provisioning Script
#
# Config-driven: a deployment is a config (a machine-profile + configs + behaviors).
# install.sh is the one generic engine — it builds a bundle from a config (from the
# component versions the machine-profile pins) and installs it. Providers are read
# from the config; nothing is hardcoded.
#
# Usage:
#   Online (host has internet):  sudo ./install.sh --project ./my-config
#   Offline — build on a dev box, install on the device:
#     ./install.sh --stage ./out --project ./my-config --arch arm64        # dev box
#     sudo ./install.sh --local ./out/anolis-<profile>-<ver>-arm64.tar.gz  # device
#
# See --help for all options.

set -euo pipefail

# =============================================================================
# Constants
# =============================================================================

readonly DEFAULT_PREFIX="/opt/anolis"
readonly DEFAULT_PORT=8080
readonly HEALTH_TIMEOUT=30
readonly HEALTH_INTERVAL=2
# Every request to the runtime gives up after these many seconds, so a port that
# accepts a connection and never answers cannot hang the install (#745).
readonly RUNTIME_CURL_CONNECT_TIMEOUT=2
readonly RUNTIME_CURL_MAX_TIME=5
# Seconds to watch a runtime that cannot be asked over HTTP (#1254). Providers
# start one after another. One that does not answer ends the runtime after the
# start of all before it, its own hello_timeout_ms (5 s unless set) and up to
# 3 s to stop it. So 15 s leave 7 s for the ones before.
readonly RUNTIME_WATCH_TIME=15
readonly ANOLIS_USER="anolis"
readonly SYSTEMD_DIR="/etc/systemd/system"
# Telemetry-export secrets live here — OUTSIDE ${PREFIX}, so phase_directories'
# `chown -R anolis` never touches this root-only file. See #137.
readonly TELEMETRY_ENV_FILE="/etc/anolis/telemetry-export.env"
# The runtime's API token, same rationale. systemd reads this as root and injects
# ANOLIS_API_TOKEN into the (User=anolis) runtime process, so the secret never
# enters runtime.yaml — which is world-readable, preserved across upgrades, and
# copied around. Generated per-device at install time, never baked into a bundle.
readonly RUNTIME_ENV_FILE="/etc/anolis/runtime.env"
# The workbench service keeps its own copy of the runtime token here (owned by
# the workbench's user, 0600). install.sh does not write it; the uninstall
# removes it with the runtime's secrets.
readonly WORKBENCH_TOKEN_FILE="/etc/anolis/workbench-runtime-token"
# Pinned for reproducible installs; override via the environment if needed.
# Capture whether the env was explicitly set BEFORE the fallback default, so a
# profile pin (components.optional.telemetry_export, #223/D12) can beat an env
# override and still warn the operator.
TELEMETRY_EXPORT_VERSION_ENV="${TELEMETRY_EXPORT_VERSION:-}"
TELEMETRY_EXPORT_VERSION="${TELEMETRY_EXPORT_VERSION:-0.3.0}"
# Observability provisioning (#162): secrets/config outside ${PREFIX}, same
# rationale as the two env files above.
readonly OBSERVABILITY_ENV_FILE="/etc/anolis/observability.env"
readonly GRAFANA_ENV_FILE="/etc/anolis/observability-grafana.env"
readonly GRAFANA_DROPIN_DIR="/etc/systemd/system/grafana-server.service.d"
readonly INFLUX_DROPIN_DIR="/etc/systemd/system/influxdb.service.d"
readonly INFLUX_HOST="http://127.0.0.1:8086"
# The influx CLI's config, with the admin token in it, as `influx setup` writes
# it. An uninstall keeps it with the instance (#514).
readonly INFLUX_CLI_CONFIG="/root/.influxdbv2/configs"
# Seconds to wait for InfluxDB to start (#1246). Its unit has no limit of its
# own, and it is ready only once every shard is loaded: with a large database on
# a slow card that can take minutes, and a limit it runs into skips the step.
readonly INFLUX_START_LIMIT=600
# Seconds for one call of the influx CLI, which has no limit of its own either.
readonly INFLUX_CLI_LIMIT=30
# The admin credentials of an InfluxDB setup that is not finished (#1246). They
# are saved before the setup request, because InfluxDB can carry out one that
# was cut off, and removed once they are recorded in OBSERVABILITY_ENV_FILE.
readonly INFLUX_SETUP_FILE="/etc/anolis/influxdb-setup.env"
# Seconds for one setup request, and after which no further one is sent.
readonly INFLUX_SETUP_LIMIT=60
readonly INFLUX_SETUP_TRY_FOR=120
# Grafana's database, which keeps the admin password it was first booted
# with, and its binary by full path: /usr/sbin is not always on PATH (#514).
readonly GRAFANA_DB="/var/lib/grafana/grafana.db"
readonly GRAFANA_BIN="/usr/sbin/grafana"
# Co-located Pi bucket retention (30 d). Raising it is a real trade-off (SD
# wear, disk growth, query cost) — see observability/README.md "Data
# Retention". Override via the environment at install time if you must.
OBSERVABILITY_RETENTION="${OBSERVABILITY_RETENTION:-720h}"

# =============================================================================
# Globals (set by argument parsing)
# =============================================================================

LOCAL_PATH=""
WITH_TELEMETRY_EXPORT=0
WITH_OBSERVABILITY=0
GRAFANA_NETWORK=0
_OBS_GRAFANA_WAS_NETWORK=0
_OBS_GRAFANA_BIND_APPLIED=0
_OBS_INFLUX_READY=0
_OBS_GRAFANA_PW_UNKNOWN=0
NO_START=0
UNINSTALL=0
ROLLBACK=0
DRY_RUN=0
PREFIX="${DEFAULT_PREFIX}"
# Whether --prefix was explicitly passed. A staged bundle bakes its prefix; on
# --local a differing EXPLICIT --prefix is refused, while no --prefix adopts the
# baked one (#222/D11). Default == baked must not trip the refusal.
PREFIX_EXPLICIT=0
# Active runtime variant (a runtime_profiles map key). Empty = the reserved
# inert default `manual`. install.sh only ever installs an inert variant.
RUNTIME_VARIANT=""
HEALTH_FAILED=0
# What phase_health saw, when that is not a runtime that gave no status (#1254).
HEALTH_FAILED_WHY=""
RUNTIME_CONFIG_NEW=0     # 1 when phase_config_runtime installed runtime.yaml from the project
# `systemctl restart anolis-runtime` failed in phase_start.
RUNTIME_RESTART_FAILED=0
# Character classes spelled out: bash reads a bracket range such as [A-Za-z]
# by the locale's collation, which under a UTF-8 locale also takes letters
# such as é (review of #916).
_ASCII_DIGITS=0123456789
_ASCII_ALNUM=ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789
# The runtime's systemd main pid before phase_start restarted it, so a failed
# restart can tell the runtime it left running from one started since.
PRE_RESTART_PID=""
# phase_health ran none of its checks, and why: curl is not on this host
# (#536), or the API is off (#1250).
HEALTH_NOT_CHECKED=0
HEALTH_NOT_CHECKED_WHY=""
# The startup safe state cannot be planned from the config on this machine's
# devices (#616): the install fails, naming the first refused action.
SAFE_STATE_UNPLANNABLE=0
SAFE_STATE_REFUSED=""
# Continue past providers' unmet host requirements (--allow-unmet-host).
ALLOW_UNMET_HOST=0
# Install an older runtime over a newer one (--allow-downgrade).
ALLOW_DOWNGRADE=0
# Keep the host's own name instead of renaming it (--keep-hostname).
KEEP_HOSTNAME=0
# --replace-config (#470): back up and replace an existing runtime.yaml and the
# provider configs the bundle ships, instead of preserving them. REPLACE_STAMP
# names every backup of one run alike.
REPLACE_CONFIG=0
REPLACE_STAMP=""

# Stage mode (build an offline bundle from a local config; dev-side, no root)
STAGE_DIR=""
PROJECT_DIR=""
TARGET_ARCH=""
STAGE_TMP=""
ASSEMBLED_PROFILE=""
ASSEMBLED_RUNTIME_VERSION=""
# Resolved telemetry-export version pin from components.optional (#223); empty
# when the profile does not pin it.
ASSEMBLED_TELEMETRY_EXPORT_PIN=""

# =============================================================================
# Output helpers
# =============================================================================

_green()  { printf '\033[0;32m%s\033[0m\n' "$*"; }
_yellow() { printf '\033[0;33m%s\033[0m\n' "$*"; }
_red()    { printf '\033[0;31m%s\033[0m\n' "$*"; }

log_ok()   { _green  "✓ $*"; }
log_skip() { _yellow "→ $*"; }
log_warn() { _yellow "⚠ $*"; }
log_err()  { _red    "✗ $*"; }
log_info() { printf  "  %s\n" "$*"; }

die() { log_err "$*"; exit 1; }

# apt with no terminal to ask on. Without it debconf warns "unable to
# initialize frontend" on every package (#515).
_apt() { DEBIAN_FRONTEND=noninteractive apt-get "$@"; }

# =============================================================================
# Argument parsing
# =============================================================================

show_help() {
    cat <<'EOF'
Usage: install.sh [OPTIONS]

Config-driven provisioning: a deployment is a config (machine-profile.yaml +
config/ + behaviors/). install.sh builds a bundle from that config — at the
component versions the machine-profile pins — and installs it.

Install:
  --project <dir>        Install online from a config: assemble + install
                         (needs internet + python3/pyyaml on this machine)
  --local <path>         Install a pre-built bundle tarball or directory (offline)

Build only (no install; run on a dev box, no root):
  --stage <out-dir>      Build an offline bundle into <out-dir> from --project
  --arch <arm64|x86_64>  Target architecture for --stage (default: host)

Common:
  --with-telemetry-export  Also install the telemetry-export service (online;
                           installed inert until secrets are provided)
  --with-observability     Also install the observability stack: InfluxDB 2.x +
                           Grafana as native apt packages + systemd services
                           (online; 30 d bucket retention; scoped tokens).
                           These services start immediately — the global
                           --no-start gates only the runtime. Both bind
                           127.0.0.1; reach Grafana over an ssh tunnel.
  --with-grafana-network   With --with-observability, open Grafana (:3000) to
                           the network. InfluxDB stays on 127.0.0.1.
  --variant <key>        Runtime variant to install, a runtime_profiles map key
                         (default: manual). Must be inert (automation off, no
                         mode-transition hooks); a non-inert variant is refused.
                         Activate automation from Operate after install.
  --no-start             Install but don't start services. Does not apply to
                         --rollback, which always restarts the runtime
  --allow-unmet-host     Install even when a provider reports unmet host
                         requirements (e.g. before the host-prep reboot). The
                         provider then starts up not ready; once the host is
                         fixed, restart the service (or reboot) to pick it up.
  --allow-downgrade      Install even when the bundle's runtime is older than
                         the installed one. Without it, the install is refused
                         before anything changes; --rollback is the way back
                         to the previous install.
  --replace-config       Replace an existing runtime config instead of
                         preserving it. It is moved to
                         runtime.yaml.replaced-<UTC time> beside it first. The
                         variant must still be inert.
  --keep-hostname        Keep this host's name. By default an arm64 host with
                         a device-tree serial is renamed anolis-<last 8 of
                         serial>; with this flag the printed URL and mDNS use
                         the existing name. Telemetry is tagged by runtime.name,
                         not the hostname.
  --uninstall            Remove anolis installation
  --rollback             Restore the previous install (binaries, project and
                         runtime.yaml) from <prefix>/.prev and restart
  --dry-run              Print what would happen without doing it (not with
                         --stage, which only downloads and writes the bundle)
  --prefix <path>        Override install prefix (default: /opt/anolis).
                         Stage-time decision: a staged bundle bakes its prefix,
                         so --local refuses a differing --prefix (re-stage instead).
  --help, -h             Show this help

Environment:
  GITHUB_TOKEN           GitHub token (optional, avoids release-download rate limits)
  OBSERVABILITY_RETENTION  InfluxDB bucket retention for --with-observability
                           (default 720h = 30 d; whole w, d, h, m and s, as in
                           1d12h, or 0 to keep everything; see observability/README.md
                           for the trade-offs before raising it)

Examples:
  # Online install from a config (host has internet):
  sudo ./install.sh --project ./my-bioreactor

  # Offline — build a bundle on a dev box, then install it on the device:
  ./install.sh --stage ./out --project ./my-bioreactor --arch arm64
  sudo ./install.sh --local ./out/anolis-my-bioreactor-<ver>-arm64.tar.gz
EOF
    exit 0
}

parse_args() {
    while [[ $# -gt 0 ]]; do
        case "$1" in
            --local)     LOCAL_PATH="${2:-}"; shift 2 ;;
            --with-telemetry-export)
                WITH_TELEMETRY_EXPORT=1
                shift ;;
            --with-observability)
                WITH_OBSERVABILITY=1
                shift ;;
            --with-grafana-network)
                GRAFANA_NETWORK=1
                shift ;;
            --no-start)  NO_START=1; shift ;;
            --allow-unmet-host) ALLOW_UNMET_HOST=1; shift ;;
            --allow-downgrade) ALLOW_DOWNGRADE=1; shift ;;
            --keep-hostname) KEEP_HOSTNAME=1; shift ;;
            --replace-config) REPLACE_CONFIG=1; shift ;;
            --uninstall) UNINSTALL=1; shift ;;
            --rollback)  ROLLBACK=1; shift ;;
            --dry-run)   DRY_RUN=1; shift ;;
            --prefix)    PREFIX="${2:-}"; PREFIX_EXPLICIT=1; shift 2 ;;
            --variant|--runtime-profile) RUNTIME_VARIANT="${2:-}"; shift 2 ;;
            --stage)     STAGE_DIR="${2:-}"; shift 2 ;;
            --project)   PROJECT_DIR="${2:-}"; shift 2 ;;
            --arch)      TARGET_ARCH="${2:-}"; shift 2 ;;
            --help|-h)   show_help ;;
            *)           die "Unknown option: $1 (use --help for usage)" ;;
        esac
    done
    if [[ ${GRAFANA_NETWORK} -eq 1 && ${WITH_OBSERVABILITY} -eq 0 ]]; then
        log_warn "--with-grafana-network has no effect without --with-observability"
    fi
    # A stage has nothing to preview: it downloads release assets and writes
    # the bundle, and do_stage reads no DRY_RUN (#532).
    if [[ -n "${STAGE_DIR}" && ${DRY_RUN} -eq 1 ]]; then
        die "--dry-run cannot be combined with --stage: a stage only downloads release assets and writes the bundle"
    fi
}

# =============================================================================
# Phase 1: Root check
# =============================================================================

phase_root_check() {
    if [[ $EUID -ne 0 ]]; then
        die "This script must be run as root. Use: sudo $0"
    fi
    log_ok "root check"
}

# =============================================================================
# Phase 2: Detect architecture
# =============================================================================

phase_detect() {
    ARCH=$(uname -m)
    case "${ARCH}" in
        aarch64|arm64) ARCH="arm64" ;;
        x86_64)        ARCH="x86_64" ;;
        *)             die "Unsupported architecture: ${ARCH}" ;;
    esac
    log_ok "detect: arch=${ARCH}"
}

# =============================================================================
# Phase 3: Prepare the bundle to install (sets BUNDLE_DIR)
#
#   --project <dir>  → config-driven online install: assemble a bundle from the
#                      config (download components + render) into a temp dir.
#   --local <path>   → offline: use a pre-built bundle tarball or directory.
# =============================================================================

phase_prepare_bundle() {
    if [[ -n "${PROJECT_DIR}" ]]; then
        # Config-driven online install: build the bundle from the config, here.
        stage_check_deps
        BUNDLE_DIR=$(mktemp -d)
        INSTALL_TMP="${BUNDLE_DIR}"
        trap _install_on_exit EXIT
        assemble_bundle "${BUNDLE_DIR}" "${ARCH}"
        log_ok "prepare: assembled bundle from ${PROJECT_DIR}"
        return
    fi

    if [[ -n "${LOCAL_PATH}" ]]; then
        if [[ -d "${LOCAL_PATH}" ]]; then
            BUNDLE_DIR="${LOCAL_PATH}"
        elif [[ -f "${LOCAL_PATH}" ]]; then
            BUNDLE_DIR=$(mktemp -d)
            INSTALL_TMP="${BUNDLE_DIR}"
            trap _install_on_exit EXIT
            tar -xzf "${LOCAL_PATH}" -C "${BUNDLE_DIR}" --strip-components=1
        else
            die "Local path is neither a file nor directory: ${LOCAL_PATH}"
        fi

        [[ -f "${BUNDLE_DIR}/manifest.json" ]] \
            || die "prepare: not an anolis bundle: ${LOCAL_PATH} has no manifest.json"
        _adopt_bundle_prefix

        log_ok "prepare: using local bundle"
        return
    fi

    die "one of --project <dir> (online) or --local <bundle> (offline) is required"
}

# #222/D11: a staged bundle bakes ${PREFIX} into the systemd unit and the
# rendered config paths. Installing at a different prefix would leave the
# unit/config pointing at the staged one — a silent broken install. Refuse
# a differing EXPLICIT --prefix; with no --prefix, adopt the baked one.
_adopt_bundle_prefix() {
    local baked_prefix
    baked_prefix=$(_manifest_prefix "${BUNDLE_DIR}/manifest.json")
    if [[ -z "${baked_prefix}" ]]; then
        if [[ "${PREFIX_EXPLICIT}" -eq 1 ]]; then
            log_warn "prepare: bundle predates prefix recording (no 'prefix' in manifest); cannot verify --prefix ${PREFIX}"
        fi
    elif [[ "${PREFIX_EXPLICIT}" -eq 1 && "${PREFIX}" != "${baked_prefix}" ]]; then
        log_err "prepare: this bundle was staged for prefix ${baked_prefix}, but --prefix ${PREFIX} was requested"
        log_info "The bundle's systemd unit and rendered configs bake the stage-time prefix."
        log_info "Re-stage for this prefix: ./install.sh --stage <out> --project <config> --prefix ${PREFIX}"
        log_info "Or install without --prefix to use the staged prefix."
        die "refusing to install a prefix-mismatched bundle"
    else
        # Adopt the baked prefix (no-op when it already matches).
        PREFIX="${baked_prefix}"
        check_prefix "refusing the bundle's staged prefix '${PREFIX}'"
    fi
}

# =============================================================================
# Phase 5: Verify checksums
# =============================================================================

phase_verify() {
    local checksums_file="${BUNDLE_DIR}/checksums.sha256"
    if [[ ! -f "${checksums_file}" ]]; then
        log_warn "verify: no checksums.sha256 in bundle (skipping verification)"
        return
    fi

    # checksums.sha256 is standard `sha256sum` output with ./-relative paths
    # generated from the bundle root, so verify it there. --quiet prints only
    # failures; the captured output names any mismatched/missing file.
    local report
    if ! report=$(cd "${BUNDLE_DIR}" && sha256sum -c --quiet checksums.sha256 2>&1); then
        local line
        while IFS= read -r line; do
            [[ -n "${line}" ]] && log_err "verify: ${line}"
        done <<< "${report}"
        die "Checksum verification failed — bundle may be corrupted"
    fi
    log_ok "verify: all checksums pass"
}

# =============================================================================
# Version check: refuse to downgrade a newer runtime (#366)
# =============================================================================

# The first X.Y.Z on stdin, or nothing. A pre-release or build suffix is
# dropped, so 0.1.44-rc1 compares equal to 0.1.44.
_version_xyz() {
    { grep -oE '[0-9]+\.[0-9]+\.[0-9]+' || true; } | head -n1
}

# X.Y.Z from a runtime's --version, empty when the binary will not run or
# reports no version. Measures the binary: an installed manifest.json can be
# stale (#345).
_runtime_binary_version() {
    [[ -x "$1" ]] || return 0
    { timeout 10 "$1" --version 2>/dev/null || true; } | _version_xyz
}

# Compare the bundle's runtime with the installed one before anything changes.
# Older is refused unless --allow-downgrade; same or newer carries on. Under
# --dry-run the verdict is reported and nothing is refused.
phase_version_check() {
    local installed incoming
    if [[ ! -f "${PREFIX}/bin/anolis-runtime" ]]; then
        log_skip "version: no installed runtime"
        return 0
    fi
    installed=$(_runtime_binary_version "${PREFIX}/bin/anolis-runtime")
    incoming=$(_runtime_binary_version "${BUNDLE_DIR}/bin/anolis-runtime")
    [[ -n "${incoming}" ]] \
        || incoming=$({ _manifest_version "${BUNDLE_DIR}/manifest.json" || true; } | _version_xyz)
    if [[ -z "${installed}" || -z "${incoming}" ]]; then
        log_warn "version: cannot compare (installed ${installed:-unknown}, bundle ${incoming:-unknown}); continuing"
        return 0
    fi

    if [[ "${incoming}" == "${installed}" ]]; then
        log_ok "version: ${incoming}, same as installed"
    elif [[ "$(printf '%s\n%s\n' "${incoming}" "${installed}" | sort -V | head -n1)" == "${installed}" ]]; then
        log_ok "version: upgrade ${installed} -> ${incoming}"
    elif [[ ${ALLOW_DOWNGRADE} -eq 1 ]]; then
        log_warn "version: downgrading the runtime from ${installed} to ${incoming} (--allow-downgrade)"
    elif [[ ${DRY_RUN} -eq 1 ]]; then
        log_warn "version: would refuse to downgrade the runtime from ${installed} to ${incoming} (pass --allow-downgrade to install it)"
    else
        log_err "version: the bundle's runtime ${incoming} is older than the installed ${installed}"
        log_info "Nothing was changed. To return to the previous install, run --rollback."
        log_info "To install ${incoming} over ${installed} anyway, re-run with --allow-downgrade."
        die "refusing to downgrade the runtime"
    fi
}

# =============================================================================
# Phase 6: System user
# =============================================================================

# The service user is a contract: host prep may create it first, and grants it
# whatever device access the platform needs (which group owns a device node is
# the platform's business, not install.sh's). install.sh only ensures it exists.
phase_system_user() {
    if id "${ANOLIS_USER}" &>/dev/null; then
        # A user kept from an earlier install keeps the groups it was given
        # then (dialout and gpio, before #318): name them, since install.sh
        # neither grants nor revokes any (#515).
        # A user in its own group only leaves grep nothing to print, and its
        # exit 1 would end the install under pipefail.
        local groups
        groups=$(id -nG "${ANOLIS_USER}" 2>/dev/null | tr ' ' '\n' | { grep -vxF "${ANOLIS_USER}" || true; } | paste -sd ' ' -)
        if [[ -n "${groups}" ]]; then
            log_skip "system user: ${ANOLIS_USER} already exists, in groups: ${groups}"
            log_info "install.sh grants no groups; device access is host prep's. To drop one: sudo gpasswd -d ${ANOLIS_USER} <group>"
        else
            log_skip "system user: ${ANOLIS_USER} already exists"
        fi
    else
        # No --create-home: it copies /etc/skel into ${PREFIX}, polluting the
        # install tree (found by the workbench deploy-parity gate). The prefix
        # is created explicitly in phase_directories.
        useradd --system --shell /usr/sbin/nologin --home-dir "${PREFIX}" "${ANOLIS_USER}" || \
            die "Failed to create system user: ${ANOLIS_USER}"
        log_ok "system user: created ${ANOLIS_USER}"
    fi
}

# =============================================================================
# Phase 9: Directories
# =============================================================================

phase_directories() {
    # Explicit modes — mkdir -p inherits the caller's umask, and a permissive
    # caller left bin/ world-writable (777) on CI (#154).
    install -d -m 755 "${PREFIX}" "${PREFIX}/bin" "${PREFIX}/config" \
        "${PREFIX}/projects" "${PREFIX}/.prev" \
        "${PREFIX}/anolis-data"
    chown -R "${ANOLIS_USER}:${ANOLIS_USER}" "${PREFIX}"
    log_ok "directories: ${PREFIX}/"
}

# =============================================================================
# Install transaction: from the backup to a passed host preflight
# =============================================================================
#
# The phases from phase_backup to phase_host_preflight replace bin/, the
# project and the runtime config, and the host preflight can only run what they
# installed. A preflight that then fails, or any die between them, would leave
# an upgrade half-installed: the next restart or reboot starts binaries the
# preflight has just refused (#535). So the directories those phases write are
# copied aside first, and anything that ends the install before the preflight
# passes puts them back, through the install's one EXIT trap: a die, a command
# that fails under `set -e`, or SIGINT, SIGTERM or SIGHUP (a dropped ssh
# session; bash runs the EXIT trap when one of these ends it).
INSTALL_TXN_DIRS=(bin config projects .prev)
INSTALL_TXN=""
INSTALL_TXN_SHELL=""
# A temp dir of the install's own (the bundle, when it was unpacked or built
# here) that the EXIT trap removes.
INSTALL_TMP=""

# The install's EXIT trap. Restore the prefix if the copy is still held, then
# remove the temp dir. Nothing may stop the restore half way: not errexit, not
# a signal, not a closed stdout.
_install_on_exit() {
    local rc=$?
    set +e
    trap '' INT TERM HUP PIPE
    _install_txn_restore
    [[ -z "${INSTALL_TMP}" ]] || rm -rf "${INSTALL_TMP}"
    exit "${rc}"
}

# What the transaction cannot work over, refused before the first change to
# the host (main) and again before copying (_install_txn_begin).
#
# A symlink at bin/, config/, projects/ or .prev: `cp -a` would save the link,
# not what it points to, and the install would write through it, so there
# would be nothing to put back.
#
# Copies left by an install that did not finish. The copy is taken into
# .install-txn.partial and renamed to .install-txn only once all four
# directories are in it. So a .partial left behind is an install killed while
# it saved the prefix, before it changed anything there: it is incomplete, and
# never a source to restore from. A .install-txn left behind (a restore that
# failed, or a kill nothing can trap, before the install committed) holds the
# copy from before that install of each directory still in it; the restore had
# already put back any that are missing. It is the only record of them: never
# overwrite or delete it. A .install-txn.done is the copy of an install that
# committed, part deleted: nothing in it is needed, and it is removed.
_install_txn_refuse_stale() {
    local txn="${PREFIX}/.install-txn" d held=()
    for d in "${INSTALL_TXN_DIRS[@]}"; do
        if [[ -L "${PREFIX}/${d}" ]]; then
            log_err "install: ${PREFIX}/${d} is a symlink. The install saves ${d} before it replaces it, so that it can put it back; it would save the link, not what it points to"
            log_info "Replace the link with the directory it points to, then run the install again."
            die "refusing to install over a symlinked ${PREFIX}/${d}"
        fi
    done
    # A rollback that was stopped has restored some of the older install and not
    # the rest, and a backup taken now would record that mix as one version.
    [[ ! -e "${PREFIX}/.rollback" ]] \
        || die "install: a --rollback of ${PREFIX} did not finish; run --rollback again first. To install over what is there instead, delete ${PREFIX}/.rollback, which holds only copies. Nothing was changed"
    if [[ -e "${txn}.done" || -L "${txn}.done" ]]; then
        log_info "install: removing ${txn}.done, the copy an earlier install took and no longer needed: that install had committed"
        rm -rf "${txn}.done" || die "install: cannot remove ${txn}.done; remove it: sudo rm -rf ${txn}.done"
    fi
    if [[ -e "${txn}.partial" || -L "${txn}.partial" ]]; then
        log_err "install: ${txn}.partial exists: an earlier install was stopped while it saved the prefix, before it changed anything there"
        log_info "That copy is incomplete; do not restore from it. ${PREFIX} is as it was before that install. Remove the copy:"
        log_info "  sudo rm -rf ${txn}.partial"
        die "refusing to install over an unfinished install"
    fi
    [[ -e "${txn}" || -L "${txn}" ]] || return 0
    for d in "${INSTALL_TXN_DIRS[@]}"; do
        if [[ -d "${txn}/${d}" && ! -L "${txn}/${d}" ]]; then held+=("${d}/"); fi
    done
    log_err "install: ${txn} exists: an earlier install stopped before it committed (once its host preflight passed) and did not put all of the prefix back"
    if [[ ${#held[@]} -gt 0 ]]; then
        local others=""
        if [[ ${#held[@]} -lt ${#INSTALL_TXN_DIRS[@]} ]]; then others="; the others were put back"; fi
        log_info "It holds ${held[*]} as they were before that install${others}. To put back each one it holds:"
        log_info "  sudo rm -rf ${PREFIX}/<dir> && sudo mv ${txn}/<dir> ${PREFIX}/<dir>"
        log_info "then remove it: sudo rm -rf ${txn}"
        log_info "Or, if ${PREFIX} is as you want it, remove the copy: sudo rm -rf ${txn}"
    else
        log_info "It holds none of bin/, config/, projects/ or .prev/: there is nothing to put back. Look at it, then remove it: sudo rm -rf ${txn}"
    fi
    die "refusing to install over an unfinished install"
}

_install_txn_begin() {
    local txn="${PREFIX}/.install-txn" d
    _install_txn_refuse_stale
    install -d -m 700 "${txn}.partial" || die "install: cannot create ${txn}.partial"
    for d in "${INSTALL_TXN_DIRS[@]}"; do
        cp -a "${PREFIX}/${d}" "${txn}.partial/${d}" || {
            rm -rf "${txn}.partial"
            die "install: cannot save ${PREFIX}/${d} before replacing it"
        }
    done
    mv "${txn}.partial" "${txn}" || { rm -rf "${txn}.partial"; die "install: cannot rename ${txn}.partial to ${txn}"; }
    INSTALL_TXN="${txn}"
    INSTALL_TXN_SHELL="${BASHPID}"
    trap _install_on_exit EXIT
}

# The host preflight passed: keep what was installed. The rename of
# .install-txn to .install-txn.done is the commit. The copy stops being one to
# restore before any of it is deleted: INSTALL_TXN is cleared, then the copy is
# renamed. An INT, TERM or HUP in those two steps is recorded, not acted on;
# once the copy is deleted the install says so and stops with that signal, the
# new install in place. The rename itself runs in a subshell that ignores
# them, so a signal to the whole process group (a ^C, a dropped ssh session)
# cannot kill `mv` (a recorded trap, unlike an ignored one, is not inherited).
# A signal during the delete restores nothing, and a .done left behind (a kill,
# a power cut) is the copy of an install that committed, which the next install
# removes. A rename that fails is a commit that failed: the install stops, and
# the EXIT trap puts the prefix back, as for any stop before the commit. What
# counts is the filesystem, not mv's status: a rename that reports failure but
# has happened is a commit. The EXIT trap stays, for the temp dir.
_install_txn_commit() {
    local txn="${INSTALL_TXN}" sig=""
    [[ -n "${txn}" ]] || return 0
    trap 'sig=INT' INT
    trap 'sig=TERM' TERM
    trap 'sig=HUP' HUP
    INSTALL_TXN=""
    if ! ( trap '' INT TERM HUP; mv "${txn}" "${txn}.done" ); then
        if [[ -d "${txn}.done" && ! -e "${txn}" ]]; then
            [[ -n "${sig}" ]] || log_warn "install: the rename of ${txn} to ${txn}.done reported failure but completed; the install is committed"
        else
            INSTALL_TXN="${txn}"
            trap - INT TERM HUP
            die "install: cannot rename ${txn} to ${txn}.done, so the install cannot commit; putting the prefix back"
        fi
    fi
    trap - INT TERM HUP
    if ! rm -rf "${txn}.done"; then
        log_warn "install: could not remove ${txn}.done, the copy this install took before it changed the prefix. The install is complete, and nothing in the copy is needed: remove it: sudo rm -rf ${txn}.done"
        log_info "  Until it is removed, the next install tries to remove it, and stops if it cannot."
    fi
    if [[ -n "${sig}" ]]; then
        log_warn "install: SIG${sig} arrived while the install committed; the new install is in place, and the install stops here, before its remaining steps: ${PREFIX}/manifest.json still describes the previous install until the next install"
        kill -s "${sig}" "${BASHPID}"
    fi
}

# Put back what _install_txn_begin saved. Called by the EXIT trap, so it runs
# at most once and only in the shell that began the transaction: a subshell
# that exits must not restore under a parent that goes on. A directory is
# deleted only once its copy is known to be there.
_install_txn_restore() {
    [[ -n "${INSTALL_TXN}" && "${BASHPID}" == "${INSTALL_TXN_SHELL}" ]] || return 0
    local txn="${INSTALL_TXN}" d unrestored=()
    INSTALL_TXN=""
    for d in "${INSTALL_TXN_DIRS[@]}"; do
        if [[ -d "${txn}/${d}" && ! -L "${txn}/${d}" ]] \
            && rm -rf "${PREFIX:?}/${d}" && mv "${txn}/${d}" "${PREFIX}/${d}"; then
            continue
        fi
        unrestored+=("${d}")
    done
    if [[ ${#unrestored[@]} -gt 0 ]]; then
        log_err "install: could not restore ${unrestored[*]} under ${PREFIX}; the copies taken before this run are in ${txn}"
        log_info "Put each one back by hand: sudo rm -rf ${PREFIX}/<dir> && sudo mv ${txn}/<dir> ${PREFIX}/<dir>"
        return 0
    fi
    rm -rf "${txn}"
    log_info "install: restored ${PREFIX}/bin, config/, projects/ and .prev/ as they were before this run"
}

# =============================================================================
# Phase 10: Backup existing binaries
# =============================================================================

# Copy the regular files in $1 to $2, and nothing else: a directory there would
# make a plain cp of them all report failure. `meta` and `state` are .prev's own.
_copy_files() {
    local file
    for file in "$1"/*; do
        [[ -f "${file}" && "${file##*/}" != meta && "${file##*/}" != state ]] || continue
        cp -- "${file}" "$2/" || return 1
    done
}

# The checksum and name of each file in .prev, the saved project and
# runtime.yaml included, and not a copy that was being made.
_prev_files() {
    ( cd "${PREFIX}/.prev" && find . \( -path ./meta -o -path ./.incoming \) -prune -o -type f -exec sha256sum {} + | LC_ALL=C sort )
}

# True when .prev holds exactly what one backup put there.
_prev_is_one_version() {
    [[ -s "${PREFIX}/.prev/meta/files" ]] && _prev_files | cmp -s - "${PREFIX}/.prev/meta/files"
}

# The project directory in the bundle, or nothing.
_incoming_project() {
    find "${BUNDLE_DIR}/projects" -mindepth 1 -maxdepth 1 -type d 2>/dev/null | head -1
}

# What this install will replace besides the binaries, for a rollback (#225):
# the installed copy of the same project, if there is one, and the active
# runtime.yaml. No install changes another project, so none is saved. Not the
# data, or the service environment files with their tokens.
_save_state() {
    local dest="$1" project
    mkdir -p "${dest}/projects" || return 1
    project=$(_incoming_project)
    project="${PREFIX}/projects/${project##*/}"
    if [[ "${project}" != "${PREFIX}/projects/" && ( -e "${project}" || -L "${project}" ) ]]; then
        cp -a "${project}" "${dest}/projects/" || return 1
    fi
    # The contents, also when it is a symlink.
    if [[ -f "${PREFIX}/config/runtime.yaml" ]]; then
        cp -pL "${PREFIX}/config/runtime.yaml" "${dest}/runtime.yaml" || return 1
    fi
}

# True when this install will change the project or runtime.yaml. The installer
# sets runtime.data_dir and runtime.data_dir_must_exist itself, so those lines,
# or a block holding only them, are no change.
_install_changes_config() {
    local incoming own='^[[:space:]]+data_dir(_must_exist)?:|^runtime:[[:space:]]*$'
    incoming=$(_incoming_project)
    [[ -n "${incoming}" ]] || return 1
    diff -rq --no-dereference "${incoming}" "${PREFIX}/projects/${incoming##*/}" >/dev/null 2>&1 || return 0
    [[ ${REPLACE_CONFIG} -eq 1 && -f "${PREFIX}/config/runtime.yaml" ]] || return 1
    _resolve_variant_src "${incoming}"
    ! cmp -s <(grep -vE "${own}" "${RESOLVED_VARIANT_SRC}") <(grep -vE "${own}" "${PREFIX}/config/runtime.yaml")
}

phase_backup() {
    if [[ ! -f "${PREFIX}/bin/anolis-runtime" ]]; then
        log_skip "backup: no existing install"
        return
    fi

    # A same-version re-run must not overwrite .prev: doing so replaces the
    # last *different* install with a copy of the current binaries and turns
    # --rollback into a no-op (#184). Skip the backup when the incoming bin/
    # payload is byte-identical to what is already installed.
    if [[ -d "${BUNDLE_DIR}/bin" ]]; then
        local identical=1 src dest
        for src in "${BUNDLE_DIR}"/bin/*; do
            [[ -f "${src}" ]] || continue
            dest="${PREFIX}/bin/$(basename "${src}")"
            if [[ ! -f "${dest}" ]] || ! cmp -s "${src}" "${dest}"; then
                identical=0
                break
            fi
        done
        # So is the project, or the runtime.yaml, that it will replace (#225).
        ! _install_changes_config || identical=0
        if [[ ${identical} -eq 1 ]]; then
            log_skip "backup: incoming binaries and project identical to installed — .prev preserved for rollback"
            return
        fi
    fi

    # .prev holds the files bin/ held and no others, with the project and
    # runtime.yaml in state/: an earlier backup's go (#543), but only once the
    # new copy is complete.
    local incoming="${PREFIX}/.prev/.incoming" file stale=()
    rm -rf "${incoming}"
    if ! mkdir "${incoming}" || ! _copy_files "${PREFIX}/bin" "${incoming}" || ! _save_state "${incoming}/state"; then
        rm -rf "${incoming}"
        log_warn "backup: failed to copy binaries, the project or runtime.yaml to .prev/; the earlier backup is kept"
        return
    fi
    for file in "${PREFIX}"/.prev/*; do
        [[ -f "${file}" && ! -f "${incoming}/${file##*/}" ]] && stale+=("${file}")
    done
    # From here until the record is written again, .prev describes no version.
    rm -f "${PREFIX}/.prev/meta/runtime-version" "${PREFIX}/.prev/meta/manifest.json" "${PREFIX}/.prev/meta/files"
    rm -rf "${PREFIX}/.prev/state"
    mv -f "${incoming}"/* "${PREFIX}/.prev/"
    rmdir "${incoming}"
    [[ ${#stale[@]} -eq 0 ]] || rm -f "${stale[@]}"
    _record_prev_meta
    log_ok "backup: existing binaries, project and runtime.yaml saved to .prev/"
}

# Record what .prev now holds so --rollback can name it (#315). The metadata
# lives in a subdirectory because replace_binaries restores only regular files.
# Metadata from an older backup is removed first: a stale name is a wrong one.
_record_prev_meta() {
    local meta="${PREFIX}/.prev/meta" ver
    rm -f "${meta}/runtime-version" "${meta}/manifest.json" "${meta}/files"
    mkdir -p "${meta}" || { log_warn "backup: cannot create ${meta}; --rollback will not name the version"; return 0; }

    # What this backup holds. A rollback goes by it only while it still matches:
    # an older install.sh adds files to .prev and knows nothing of this record.
    _prev_files > "${meta}/files" || rm -f "${meta}/files"

    ver=$(timeout 10 "${PREFIX}/bin/anolis-runtime" --version 2>/dev/null | head -n1) || ver=""
    if [[ -n "${ver}" ]]; then
        printf '%s\n' "${ver}" > "${meta}/runtime-version"
    else
        log_warn "backup: could not read the runtime version; --rollback will not name it"
    fi

    # Record manifest.json only when it describes the runtime being saved. A
    # rollback of an older backup can leave a newer install's manifest in
    # place, and recording that would have the next rollback restore it.
    if [[ -f "${PREFIX}/manifest.json" ]]; then
        local measured="" listed
        measured=$(grep -oE '[0-9]+\.[0-9]+\.[0-9]+' <<< "${ver}" | head -n1) || measured=""
        listed=$(_manifest_version "${PREFIX}/manifest.json")
        if [[ -n "${measured}" && "${listed}" == "${measured}" ]]; then
            cp "${PREFIX}/manifest.json" "${meta}/manifest.json" || true
        else
            log_warn "backup: ${PREFIX}/manifest.json lists version ${listed:-unknown} but the saved runtime is ${measured:-unknown}; not recording it"
        fi
    fi
}

# Name the rollback target from the metadata _record_prev_meta wrote.
_print_rollback_target() {
    local meta="${PREFIX}/.prev/meta" ver=""
    [[ -f "${meta}/runtime-version" ]] && ver=$(head -n1 "${meta}/runtime-version")
    if [[ -n "${ver}" ]]; then
        log_info "rollback target: ${ver}"
    else
        log_warn "rollback target: version unknown (not recorded when this backup was taken)"
    fi
    if [[ -f "${meta}/manifest.json" ]]; then
        log_info "rollback target components: ${meta}/manifest.json"
    fi
    _prev_is_one_version || log_warn "rollback target: ${PREFIX}/.prev does not match a record of what one version had (an older install.sh wrote to it, or it was interrupted). It may hold binaries of several versions: none is moved out of ${PREFIX}/bin, and the project and runtime.yaml are not restored"
}

# =============================================================================
# Phase 11: Install binaries
# =============================================================================

# Replace binaries without writing a running executable in place: overwriting
# the text of an executing ELF fails with ETXTBSY (#181), so copy to a temp
# name in the same directory and rename over the destination. The rename swaps
# the directory entry while a running process keeps its old inode until the
# service restart that install and rollback both perform.
replace_binaries() {
    local src_dir="$1" dest_dir="$2"
    local src name tmp
    for src in "${src_dir}"/*; do
        [[ -f "${src}" ]] || continue
        name=$(basename "${src}")
        tmp="${dest_dir}/.${name}.tmp.$$"
        if ! cp "${src}" "${tmp}" || ! mv -f "${tmp}" "${dest_dir}/${name}"; then
            rm -f "${tmp}"
            return 1
        fi
    done
}

# The binaries in ${PREFIX}/bin that a bundle can ship and the directory $1 does
# not have, one per line. Anything else there is the operator's own: another
# name, such as anolis-provider-x.bak, or a symlink.
_binaries_not_in() {
    local LC_ALL=C file name
    for file in "${PREFIX}"/bin/anolis-*; do
        name=${file##*/}
        [[ -f "${file}" && ! -L "${file}" && "${name}" =~ ^anolis-(runtime|provider-[a-z0-9-]+)$ && ! -f "$1/${name}" ]] \
            && printf '%s\n' "${name}"
    done
    return 0
}

phase_install_binaries() {
    if [[ ! -d "${BUNDLE_DIR}/bin" ]]; then
        die "Bundle missing bin/ directory"
    fi

    replace_binaries "${BUNDLE_DIR}/bin" "${PREFIX}/bin" \
        || die "install binaries: failed to replace binaries in ${PREFIX}/bin"
    # Named, not removed: this runs as root, and a kept runtime.yaml may use one
    # in a form the installer cannot read (#543).
    local extra
    extra=$(_binaries_not_in "${BUNDLE_DIR}/bin" | paste -sd ' ')
    [[ -z "${extra}" ]] || log_warn "install binaries: left in ${PREFIX}/bin, though this version does not ship them: ${extra}. Delete them if nothing uses them"
    chmod +x "${PREFIX}"/bin/*
    chown "${ANOLIS_USER}:${ANOLIS_USER}" "${PREFIX}"/bin/*
    log_ok "install binaries: $(find "${BUNDLE_DIR}/bin/" -maxdepth 1 -type f -printf '%f ' 2>/dev/null || ls "${BUNDLE_DIR}/bin/")"
}

# =============================================================================
# Phase 12: Config (project) — always overwrite
# =============================================================================

phase_config_project() {
    # Determine profile name from bundle
    local profile_dir
    profile_dir=$(find "${BUNDLE_DIR}/projects" -mindepth 1 -maxdepth 1 -type d 2>/dev/null | head -1)

    if [[ -z "${profile_dir}" ]]; then
        log_warn "config (project): no projects/ in bundle"
        return
    fi

    local profile_name
    profile_name=$(basename "${profile_dir}")
    INSTALLED_PROFILE="${profile_name}"

    rm -rf "${PREFIX}/projects/${profile_name}"
    cp -r "${profile_dir}" "${PREFIX}/projects/${profile_name}"
    chown -R "${ANOLIS_USER}:${ANOLIS_USER}" "${PREFIX}/projects/${profile_name}"
    log_ok "config (project): ${profile_name}"
}

# =============================================================================
# Phase 13: Config (runtime) — skip if exists
# =============================================================================

# Resolve the active variant (RUNTIME_VARIANT, default `manual`) to its bundled
# config path within <profile_dir>, or die. Read-only; sets RESOLVED_VARIANT_SRC.
# A deployment MUST declare a runtime_profiles map; the variant is resolved by
# map key, never by filename (a name cannot be trusted — anolishq/anolis-workbench#254).
# Called directly (not in $(...)) so die aborts the whole install.
RESOLVED_VARIANT_SRC=""
_resolve_variant_src() {
    local profile_dir="$1"
    local mp="${profile_dir}/machine-profile.yaml"
    local variant="${RUNTIME_VARIANT:-manual}"

    local keys
    keys=$(_profile_variant_keys "${mp}")
    if [[ -z "${keys}" ]]; then
        log_err "config (runtime): machine profile has no runtime_profiles map (${mp})"
        die "refusing to install without a runtime_profiles map"
    fi

    local rel
    rel=$(_profile_variant_path "${mp}" "${variant}")
    if [[ -z "${rel}" ]]; then
        log_err "config (runtime): variant '${variant}' is not in runtime_profiles (available: ${keys% })"
        die "unknown runtime variant '${variant}'"
    fi

    RESOLVED_VARIANT_SRC="${profile_dir}/config/$(basename "${rel}")"
    if [[ ! -f "${RESOLVED_VARIANT_SRC}" ]]; then
        die "config (runtime): variant '${variant}' resolves to a missing file: ${RESOLVED_VARIANT_SRC}"
    fi
}

# Read-only preflight: resolve + inert-verify the variant BEFORE any filesystem
# mutation (binary replacement, config overwrite), so a bad selection aborts
# cleanly instead of leaving new binaries against an un-updated config.
preflight_variant_selection() {
    local profile_dir
    profile_dir=$(find "${BUNDLE_DIR}/projects" -mindepth 1 -maxdepth 1 -type d 2>/dev/null | head -1)
    [[ -n "${profile_dir}" ]] || die "config (runtime): no projects/ in bundle"
    _resolve_variant_src "${profile_dir}"
    # A fresh install must select an inert variant, and so must a replace; an
    # existing (operator-edited) config is otherwise preserved and only warned
    # on in phase_config_runtime.
    if [[ ! -f "${PREFIX}/config/runtime.yaml" || ${REPLACE_CONFIG} -eq 1 ]]; then
        verify_inert_runtime_config "${RESOLVED_VARIANT_SRC}" die
    fi
}

# Move an existing config aside for --replace-config, beside it, and log both
# paths (#470).
_backup_replaced_config() {
    local path="$1"
    [[ -n "${REPLACE_STAMP}" ]] || REPLACE_STAMP=$(date -u +%Y%m%dT%H%M%SZ)
    local backup="${path}.replaced-${REPLACE_STAMP}"
    mv "${path}" "${backup}" || die "config: could not back up ${path} to ${backup}"
    log_info "config: replacing ${path}; the previous file is at ${backup}"
}

# The runtime resolves a default or relative runtime.data_dir against the
# config file's directory (#562), not the unit's WorkingDirectory. Name it in
# the installed config, so an install or upgrade moves neither the e-stop latch
# nor the run journal: an absent key becomes <prefix>/anolis-data, where
# WorkingDirectory=${PREFIX} put it, a relative one is resolved by
# _relative_data_dir, and an absolute one is left alone. A one-line
# `runtime: {...}` is not edited.
# A latch file or a non-empty run index: the runtime creates runs/ at every
# start, so a directory alone says only that a runtime started there.
_holds_runtime_data() {
    local latch
    for latch in "$1"/estop/*.json; do
        [[ -e "${latch}" ]] && return 0
    done
    [[ -s "$1/runs/index.jsonl" ]]
}

# A relative runtime.data_dir means what the runtime makes of it: the config's
# directory, so a variant can name ../anolis-data and keep it through a copy
# over runtime.yaml (#643). A preserved one may have been written for a runtime
# before 0.2.0, which resolved it against WorkingDirectory=<prefix>: keep that
# place if it holds a latch or a run journal and the config's does not.
_relative_data_dir() {
    local cfg="$1" rel="$2" how="$3"
    local beside old
    beside=$(realpath -m -s -- "$(dirname "${cfg}")/${rel}")
    old=$(realpath -m -s -- "${PREFIX}/${rel}")
    if [[ "${how}" == preserved ]] && ! _holds_runtime_data "${beside}" && _holds_runtime_data "${old}"; then
        printf '%s' "${old}"
    else
        printf '%s' "${beside}"
    fi
}

# Set runtime.$2 to $3 in the config $1. Fails, changing nothing, when the
# runtime block is written on one line.
_set_runtime_key() {
    local cfg="$1" key="$2" want="$3" current
    ! grep -qE '^runtime:[[:space:]]*[^[:space:]#]' "${cfg}" || return 1
    current=$(_yaml_block_value "${cfg}" runtime "${key}")
    local tmp="${cfg}.${key}.$$"
    # Through the environment: -v would read a backslash in the path as an escape.
    want="${want}" key="${key}" awk '
        BEGIN { want = ENVIRON["want"]; key = ENVIRON["key"] }
        NR == FNR {
            if (/^[^[:space:]#]/) { in_blk = ($1 == "runtime:") }
            else if (in_blk && indent == "" && /^[[:space:]]+[^[:space:]#]/) { match($0, /^[[:space:]]+/); indent = substr($0, 1, RLENGTH) }
            if (/^runtime:/) { has_blk = 1 }
            next
        }
        FNR == 1 { if (indent == "") indent = "  "; in_blk = 0 }
        /^[^[:space:]#]/ { in_blk = ($1 == "runtime:") }
        in_blk && $1 == key ":" { print indent key ": " want; done = 1; next }
        { print }
        /^runtime:/ && !done && !has_dd { print indent key ": " want; done = 1 }
        END { if (!has_blk) { print "runtime:"; print indent key ": " want } }
    ' has_dd="${current:+1}" "${cfg}" has_dd="${current:+1}" "${cfg}" > "${tmp}" || { rm -f "${tmp}"; die "config (runtime): could not edit ${cfg}"; }
    # Callers test this function, which turns errexit off in it.
    if ! chown --reference="${cfg}" "${tmp}" || ! chmod --reference="${cfg}" "${tmp}" || ! mv "${tmp}" "${cfg}"; then
        rm -f "${tmp}"
        die "config (runtime): could not edit ${cfg}"
    fi
}

_set_runtime_data_dir() { _set_runtime_key "$1" data_dir "$2"; }

# The file whose presence tells the runtime that data_dir is its store (#1077).
readonly STORE_MARKER=".anolis-store"

# A data_dir this install can vouch for, $1 being the config's: the prefix
# default unless fstab mounts a disk there that is not mounted now, a directory
# with a disk mounted on it, or one that already holds data. An empty directory
# under a mount point that is not mounted is what the runtime would otherwise
# start unlatched on, so it is never vouched for.
_store_vouched_for() {
    local dd="$1"
    [[ -e "${dd}/${STORE_MARKER}" ]] && return 0
    [[ -d "${dd}" ]] || return 1
    if [[ "${dd}" == "${PREFIX}/anolis-data" ]]; then
        mountpoint -q "${dd}" && return 0
        findmnt --fstab -n -M "${dd}" >/dev/null 2>&1 && return 1
        return 0
    fi
    mountpoint -q "${dd}" || _holds_runtime_data "${dd}"
}

# Write the marker into the config's data_dir and set runtime.data_dir_must_exist,
# so the runtime holds a stop when that disk is not there at a later start
# (#1077). Only where the store can be vouched for; elsewhere the key stays as it
# is, with a warning that says how to turn it on.
_vouch_for_store() {
    local cfg="$1" dd must marker
    dd=$(_yaml_block_value "${cfg}" runtime data_dir)
    [[ "${dd}" == /* ]] || return 0
    marker="${dd}/${STORE_MARKER}"
    must=$(_yaml_block_value "${cfg}" runtime data_dir_must_exist)
    # The spellings yaml-cpp reads as true are true here too.
    case "${must}" in
        true | True | TRUE | yes | Yes | YES | on | On | ON | y | Y) must=true ;;
    esac
    # An operator's own value stays: false is a choice, not a missing key.
    if [[ -n "$(_yaml_block_value "${cfg}" runtime data_dir_must_exist present)" && "${must}" != true ]]; then
        log_info "config (runtime): runtime.data_dir_must_exist is ${must:-empty} in ${cfg}; kept"
        return 0
    fi
    # The installer runs as root in a directory the service user owns: it never
    # writes through a link it did not make.
    if [[ -L "${marker}" ]]; then
        log_warn "config (runtime): ${marker} is a symbolic link; not written through, and runtime.data_dir_must_exist is left as it is"
        return 0
    fi
    if ! _store_vouched_for "${dd}"; then
        if [[ "${must}" == true ]]; then
            log_warn "config (runtime): ${dd} has no ${STORE_MARKER}; the runtime will start latched until the disk is mounted, or until: touch ${dd}/${STORE_MARKER}"
        else
            log_warn "config (runtime): ${dd} is not a mounted disk and holds no data, so the runtime cannot tell it from a disk that failed to mount. Once the right disk is there: touch ${dd}/${STORE_MARKER}, and set runtime.data_dir_must_exist: true in ${cfg}"
        fi
        return 0
    fi
    if [[ ! -e "${marker}" ]]; then
        # noclobber: a link put there after the check makes the write fail.
        if ! (set -o noclobber && : >"${marker}") || ! chown -h "${ANOLIS_USER}:${ANOLIS_USER}" "${marker}"; then
            log_warn "config (runtime): could not write ${marker}; runtime.data_dir_must_exist stays as it is"
            return 0
        fi
    fi
    [[ "${must}" == true ]] && return 0
    if ! _set_runtime_key "${cfg}" data_dir_must_exist true; then
        log_warn "config (runtime): ${cfg} has a one-line runtime block; add runtime.data_dir_must_exist: true to it"
        return 0
    fi
    log_ok "config (runtime): runtime.data_dir_must_exist is true; ${dd} holds ${STORE_MARKER}"
}

_pin_runtime_data_dir() {
    local cfg="$1" how="$2"
    local current
    current=$(_yaml_block_value "${cfg}" runtime data_dir)
    [[ "${current}" == /* ]] && return 0
    local want="${PREFIX}/anolis-data"
    [[ -n "${current}" ]] && want=$(_relative_data_dir "${cfg}" "${current}" "${how}")
    if ! _set_runtime_data_dir "${cfg}" "${want}"; then
        log_warn "config (runtime): ${cfg} has a one-line runtime block; add runtime.data_dir: ${want} to it, or the runtime keeps its data beside the config"
        return 0
    fi
    if [[ "${how}" == preserved ]]; then
        log_info "config (runtime): set runtime.data_dir to ${want} in ${cfg}, where the runtime already kept its data"
    else
        log_ok "config (runtime): runtime.data_dir is ${want}"
    fi
}

phase_config_runtime() {
    local dest="${PREFIX}/config/runtime.yaml"
    local variant="${RUNTIME_VARIANT:-manual}"

    _resolve_variant_src "${BUNDLE_DIR}/projects/${INSTALLED_PROFILE:-}"
    local src="${RESOLVED_VARIANT_SRC}"

    if [[ -f "${dest}" && ${REPLACE_CONFIG} -eq 1 ]]; then
        verify_inert_runtime_config "${src}" die
        _backup_replaced_config "${dest}"
        cp "${src}" "${dest}"
        chown "${ANOLIS_USER}:${ANOLIS_USER}" "${dest}"
        log_ok "config (runtime): replaced with variant '${variant}'"
        RUNTIME_CONFIG_NEW=1
        _pin_runtime_data_dir "${dest}" new
        _vouch_for_store "${dest}"
    elif [[ -f "${dest}" ]]; then
        # Preserve an operator-edited/activated config across upgrades; only warn
        # if it is not inert (they may have activated automation from Operate).
        log_skip "config (runtime): ${dest} exists (preserved)"
        if [[ -n "${RUNTIME_VARIANT}" ]]; then
            log_warn "config (runtime): --variant '${RUNTIME_VARIANT}' NOT applied; ${dest} is preserved."
            log_info "To switch variants, re-run with --replace-config, which backs ${dest} up first, or edit it directly."
        fi
        verify_inert_runtime_config "${dest}" warn
        warn_kept_project_paths "${dest}"
        _pin_runtime_data_dir "${dest}" preserved
        _vouch_for_store "${dest}"
    else
        verify_inert_runtime_config "${src}" die
        cp "${src}" "${dest}"
        chown "${ANOLIS_USER}:${ANOLIS_USER}" "${dest}"
        log_ok "config (runtime): installed variant '${variant}'"
        RUNTIME_CONFIG_NEW=1
        _pin_runtime_data_dir "${dest}" new
        _vouch_for_store "${dest}"
    fi

    preflight_runtime_config "${dest}"
}

# The project under ${PREFIX}/projects that the path $1 is in, if it is not the
# one just installed.
_other_project() {
    local rest="${1#"${PREFIX}/projects/"}"
    [[ "${rest}" != "$1" && "${rest}" == */* && "${rest%%/*}" != "${INSTALLED_PROFILE}" ]] && printf '%s' "${rest%%/*}"
    return 0
}

# A kept runtime.yaml can start its providers on another project's configs, and
# run its behaviour tree: an upgrade under a new project name writes
# ${PREFIX}/projects/<new>/ next to the old project, which stays on disk, so the
# old paths keep resolving and nothing fails (#439, #1003). Name each one, say
# how to switch, and leave the file as it is. The workbench shows only warnings
# that start with "config (runtime):" and say "preserved", so the advice does.
warn_kept_project_paths() {
    local cfg="$1"
    [[ -n "${INSTALLED_PROFILE:-}" ]] || return 0
    local root="${PREFIX}/projects/"
    local id conf tree project target others=""
    while IFS=$'\t' read -r id _ conf; do
        project=$(_other_project "${conf}")
        [[ -n "${project}" ]] || continue
        others+="${project}"$'\n'
        target="${root}${INSTALLED_PROFILE}/${conf#"${root}${project}/"}"
        log_warn "config (runtime): provider '${id}' still reads ${conf} from project '${project}', not ${target}$(_if_missing "${target}"); ${cfg} is preserved"
    done < <(_runtime_providers "${cfg}")
    tree=$(_yaml_block_value "${cfg}" automation behavior_tree)
    project=$(_other_project "${tree}")
    if [[ -n "${project}" ]]; then
        others+="${project}"$'\n'
        target="${root}${INSTALLED_PROFILE}/${tree#"${root}${project}/"}"
        log_warn "config (runtime): the behaviour tree is still ${tree} from project '${project}', not ${target}$(_if_missing "${target}"); installs of '${INSTALLED_PROFILE}' do not update it, and ${cfg} is preserved"
    fi
    [[ -n "${others}" ]] || return 0

    while read -r project; do
        log_warn "config (runtime): ${cfg} is preserved; to switch, replace ${root}${project}/ with ${root}${INSTALLED_PROFILE}/ in it and restart anolis-runtime. Nothing else on the machine changes"
    done < <(printf '%s' "${others}" | sort -u)
    log_warn "config (runtime): --replace-config switches too, but the file is not preserved: it is set aside, and replaced by 'manual' or the --variant you name, which must be one that does not start automation. Automation or telemetry that this machine runs now stops if that variant does not have it"
    log_info "  To check the file after an edit: sudo sh -c 'set -a; . ${RUNTIME_ENV_FILE}; ${PREFIX}/bin/anolis-runtime --check-config ${cfg}'"
}

# " (which is not there)" when the file $1 is missing.
_if_missing() {
    [[ -e "$1" ]] || printf ' (which is not there)'
}

# Matches is_loopback_bind() in core/runtime/config.cpp: an address, not a name
# that starts like one (#539).
_is_loopback_bind() {
    local LC_ALL=C
    local octet='(25[0-5]|2[0-4][0-9]|1[0-9][0-9]|[1-9]?[0-9])'
    [[ "$1" == "::1" || "$1" == "localhost" || "$1" =~ ^127(\.${octet}){3}$ ]]
}

# Refuse to install a runtime config the runtime is guaranteed to reject at
# startup. install.sh once emitted `bind: 0.0.0.0` with auth off — a combination
# the runtime always refuses — and nothing here noticed; the service simply
# crash-looped while the install reported success (#172). This mirrors the guard
# in core/runtime/config.cpp so the failure surfaces as an actionable install
# error instead of a boot loop, and it covers operator-edited configs preserved
# across upgrades too.
preflight_runtime_config() {
    local cfg="$1"
    local bind="127.0.0.1" key value reason
    # The reader is not a YAML parser: where it cannot read the http block as
    # the runtime does, refuse rather than guess (#530). An awk that fails has
    # read nothing, so that is refused too.
    if ! reason=$(_yaml_block_check "${cfg}" "enabled bind port auth_enabled allow_insecure_bind"); then
        die "config (runtime): cannot verify the http settings in ${cfg}: the installer's reader failed (awk); check it with: anolis-runtime --check-config ${cfg}"
    fi
    if [[ -n "${reason}" ]]; then
        die "config (runtime): cannot verify the http settings in ${cfg}: ${reason} is not supported by the installer's reader; simplify it, or check it with: anolis-runtime --check-config ${cfg}"
    fi

    # The runtime reads these with yaml-cpp's as<bool>() and refuses the whole
    # config when one that is present is not a boolean it accepts, an empty
    # value included.
    for key in enabled auth_enabled allow_insecure_bind; do
        [[ -n "$(_yaml_block_value "${cfg}" http "${key}" present)" ]] || continue
        value=$(_http_value "${cfg}" "${key}")
        if [[ -z "$(_yaml_bool "${value}")" ]]; then
            die "config (runtime): http.${key} '${value}' in ${cfg} is not a boolean the runtime accepts (true/false, yes/no, on/off)"
        fi
    done

    # validate_config checks the bind only with the HTTP server on.
    [[ "$(_yaml_bool "$(_http_value "${cfg}" enabled)")" != false ]] || return 0

    # Only an absent bind is the loopback default: `bind: ""` binds "", and a
    # key with no value is "null" to the runtime, both non-loopback.
    if [[ -n "$(_yaml_block_value "${cfg}" http bind present)" ]]; then
        bind=$(_http_value "${cfg}" bind)
    fi

    if _is_loopback_bind "${bind}"; then
        return 0
    fi

    if [[ "$(_yaml_bool "$(_http_value "${cfg}" auth_enabled)")" == true ]] \
        || [[ "$(_yaml_bool "$(_http_value "${cfg}" allow_insecure_bind)")" == true ]]; then
        return 0
    fi

    log_err "config (runtime): http.bind '${bind}' is non-loopback but authentication is disabled"
    log_info "The runtime would refuse to start. In ${cfg}, set:"
    log_info "  http.auth_enabled: true       (recommended)"
    log_info "  http.allow_insecure_bind: true  (exposes an unauthenticated control API)"
    log_info "or bind loopback: an address such as 127.0.0.1, ::1 or localhost, without a port"
    die "refusing to install a runtime config that cannot start"
}

# Provision the runtime's API token. Generated per-device at install time — never
# baked into a bundle, which is a redistributable artifact that may be installed
# on many machines. Reused when already present, so upgrading does not invalidate
# tokens already issued to clients.
phase_runtime_auth() {
    _warn_config_api_token
    install -d -m 755 /etc/anolis

    if [[ -f "${RUNTIME_ENV_FILE}" ]] \
        && grep -qE '^ANOLIS_API_TOKEN=[^[:space:]]' "${RUNTIME_ENV_FILE}"; then
        chmod 600 "${RUNTIME_ENV_FILE}"
        chown root:root "${RUNTIME_ENV_FILE}"
        log_skip "auth: existing API token preserved (${RUNTIME_ENV_FILE})"
        return
    fi

    local token
    token=$(_generate_api_token) || die "auth: failed to generate an API token"

    # Create with the restrictive mode BEFORE the secret is written into it — a
    # plain redirect would briefly leave the token world-readable.
    install -m 600 -o root -g root /dev/null "${RUNTIME_ENV_FILE}"
    printf 'ANOLIS_API_TOKEN=%s\n' "${token}" > "${RUNTIME_ENV_FILE}"
    log_ok "auth: API token generated (${RUNTIME_ENV_FILE})"
}

# The runtime reads ANOLIS_API_TOKEN only when the config sets no
# http.auth_token, so a literal one in the installed runtime.yaml replaces the
# per-device token in runtime.env (#529). Staging refuses such a config; a
# bundle staged before that, or a config edited on the device, can still carry
# one. Warn, naming the file and never the value.
_warn_config_api_token() {
    _config_sets_api_token || return 0
    log_warn "auth: ${PREFIX}/config/runtime.yaml sets http.auth_token; the runtime uses it, not the token in ${RUNTIME_ENV_FILE}"
    log_info "  Every device with this config accepts that same token. Remove the key to use this device's own."
}

# 256 bits of hex. openssl is not guaranteed on a minimal image; /dev/urandom is.
_generate_api_token() {
    local token
    if command -v openssl &>/dev/null; then
        token=$(openssl rand -hex 32)
    else
        token=$(od -An -tx1 -N32 /dev/urandom | tr -d ' \n')
    fi

    [[ "${token}" =~ ^[0-9a-f]{64}$ ]] || return 1
    printf '%s' "${token}"
}

# =============================================================================
# Host preflight (anolis#318)
# =============================================================================
#
# Before anything starts, run what the service will run, as the user it will
# run as, from the directory it will start in:
#   - every binary's --version: a binary this host cannot load (glibc or
#     libstdc++ too old) fails here with the loader's own message;
#   - each provider's --check-host <its config> (executable profile v1 §6): what
#     that provider needs from the host. install.sh prints the requirements and
#     never interprets them; their meaning is the provider's.
# Unmet requirements fail the install unless --allow-unmet-host is given (the
# provider then starts up not ready). A binary that cannot run, or an envelope
# with exit 2 (evaluated, could not decide), always fails. A provider that gives
# no answer (a non-zero exit with no JSON: it predates the verb, or it exited 2
# on a config it could not read, which the profile lets it do with empty
# stdout) is reported with its stderr and skipped, as the conformance harness
# skips it.

# Run a command as the service user from ${PREFIX} (the unit's WorkingDirectory).
# runuser uses the user's groups from /etc/group, as a User= service gets them.
_run_as_service() {
    ( cd "${PREFIX}" && runuser -u "${ANOLIS_USER}" -- "$@" )
}

# Print "<id>\t<command>\t<config>" for each provider in a runtime config; the
# config is the value after --config in args (flow or block list).
_runtime_providers() {
    local cfg="$1"
    [[ -f "${cfg}" ]] || return 0
    awk '
        function flush() {
            if (id != "") print id "\t" cmd "\t" conf
            id = ""; cmd = ""; conf = ""; want = 0; in_args = 0
        }
        { sub(/\r$/, "") }
        /^[[:alpha:]]/ { if (in_blk) flush(); in_blk = ($1 == "providers:"); next }
        !in_blk { next }
        $1 == "-" && $2 == "id:" { flush(); id = $3; gsub(/["\047]/, "", id); next }
        in_args && $1 == "-" {
            v = $2; gsub(/["\047]/, "", v)
            if (want) { conf = v; want = 0 } else if (v == "--config") { want = 1 }
            next
        }
        { in_args = 0 }
        $1 == "command:" { cmd = $2; gsub(/["\047]/, "", cmd); next }
        $1 == "args:" {
            line = $0
            sub(/^[^:]*:[[:space:]]*/, "", line)
            if (line ~ /^\[/) {
                gsub(/[][",\047]/, " ", line)
                n = split(line, a, " ")
                for (i = 1; i < n; i++) if (a[i] == "--config") conf = a[i + 1]
            } else {
                in_args = 1
            }
            next
        }
        END { if (in_blk) flush() }
    ' "${cfg}"
}

# Print a --check-host envelope's unmet and unknown requirements, indented.
_print_host_requirements() {
    local file="$1"
    if command -v python3 &>/dev/null; then
        python3 - "${file}" <<'PY' && return 0
import json, sys
doc = json.load(open(sys.argv[1]))
for r in doc.get("requirements", []):
    status = r.get("status")
    if status not in ("unmet", "unknown"):
        continue
    print(f"    {r.get('id', '?')} ({status}): {r.get('detail', '')}")
    if status == "unmet" and r.get("remedy"):
        print(f"      fix: {r['remedy']}")
PY
    fi
    sed 's/^/    /' "${file}"
}

# Export the two variables the runtime reads from the systemd environment file
# $1, one pair of quotes around the value removed. Read as data, never as shell,
# and no other name: it could be one this script uses.
_export_runtime_tokens() {
    local line value
    [[ -f "$1" ]] || return 0
    while IFS= read -r line || [[ -n "${line}" ]]; do
        [[ "${line}" =~ ^(ANOLIS_API_TOKEN|INFLUXDB_TOKEN)= ]] || continue
        value="${line#*=}"
        if [[ "${value}" =~ ^\"(.*)\"$ || "${value}" =~ ^\'(.*)\'$ ]]; then value="${BASH_REMATCH[1]}"; fi
        export "${line%%=*}=${value}"
    done < "$1"
}

# Why the runtime refused the config $1, from its output in $2 and $3 and its
# exit status $4. Never the text of the config: a token can be on any line of it,
# and this output is often piped to a log.
_print_config_refusal() {
    local cfg="$1" why
    why=$(cat "$2" "$3" | grep -E '^ERROR' | tail -3) || true
    [[ -n "${why}" ]] || why=$(cat "$2" "$3" | tail -5)
    why="${why:-(it printed nothing)}"
    printf '    %s\n' "${why//$'\n'/$'\n    '}"
    log_info "  anolis-runtime --check-config exited $4"
    # A refusal of the tree itself starts "automation.behavior_tree: "; one of
    # a key in this file, such as the old automation.behavior_tree_path, is
    # this file's to fix.
    [[ "${why}" != *"automation.behavior_tree: "* ]] || return 0
    if [[ ${RUNTIME_CONFIG_NEW} -eq 1 ]]; then
        log_info "  The file came from the project's $(basename "${RESOLVED_VARIANT_SRC:-variant}"); fix it there."
    else
        log_info "  The file is the one this machine already had; fix it in ${cfg}, then install again."
    fi
    [[ "${why}" != *"yaml-cpp: error at line "* && "${why}" != *" (line "* ]] \
        || log_info "  The installer can have added a line or two above, so look a little higher than the line named."
}

phase_host_preflight() {
    local tmp out err
    tmp=$(mktemp -d) || die "host preflight: cannot create a temp dir"
    out="${tmp}/out"
    err="${tmp}/err"
    local failed=0 unmet=0

    if _run_as_service "${PREFIX}/bin/anolis-runtime" --version >"${out}" 2>"${err}"; then
        log_ok "host preflight: anolis-runtime runs as ${ANOLIS_USER}"
        # The preflight of the config reads a subset of YAML, and passes some
        # files the runtime cannot parse (#743). Ask the runtime itself, with the
        # tokens the service gives it, which a config with auth on needs. They
        # go through the environment, so no argument list shows them.
        local cfg="${PREFIX}/config/runtime.yaml"
        if [[ ! -f "${cfg}" ]]; then
            :
        elif ( _export_runtime_tokens "${RUNTIME_ENV_FILE}"
               _run_as_service "${PREFIX}/bin/anolis-runtime" --check-config "${cfg}" ) >"${out}" 2>"${err}"; then
            log_ok "host preflight: anolis-runtime loads ${cfg}"
        else
            local refused=$?
            log_err "host preflight: anolis-runtime cannot load ${cfg}"
            _print_config_refusal "${cfg}" "${out}" "${err}" "${refused}"
            failed=1
        fi
    else
        log_err "host preflight: anolis-runtime cannot run on this host as ${ANOLIS_USER}"
        sed 's/^/    /' "${err}" | head -5
        failed=1
    fi

    local id cmd conf rc
    while IFS=$'\t' read -r id cmd conf; do
        [[ -n "${cmd}" ]] || continue
        if ! _run_as_service "${cmd}" --version >"${out}" 2>"${err}"; then
            log_err "host preflight: ${id}: ${cmd} cannot run on this host as ${ANOLIS_USER}"
            sed 's/^/    /' "${err}" | head -5
            failed=1
            continue
        fi
        if [[ -z "${conf}" ]]; then
            log_warn "host preflight: ${id}: no --config in its runtime.yaml args; host requirements not checked"
            continue
        fi
        rc=0
        _run_as_service "${cmd}" --check-host "${conf}" >"${out}" 2>"${err}" || rc=$?
        # Same rule as the conformance harness: a non-zero exit with no JSON on
        # stdout gave no answer (an older provider, or a config it could not
        # read). Show its stderr so either is visible, and move on.
        if [[ ${rc} -ne 0 ]] && ! grep -q '^[[:space:]]*[{[]' "${out}"; then
            log_warn "host preflight: ${id}: --check-host gave no answer (exit ${rc}); host requirements not checked"
            sed 's/^/    /' "${err}" | head -3
            continue
        fi
        case ${rc} in
            0)
                log_ok "host preflight: ${id}: host requirements met"
                _print_host_requirements "${out}"
                ;;
            1)
                log_err "host preflight: ${id}: host requirements unmet"
                _print_host_requirements "${out}"
                unmet=1
                ;;
            2)
                log_err "host preflight: ${id}: could not evaluate its host requirements (config ${conf})"
                sed 's/^/    /' "${err}" | head -5
                failed=1
                ;;
            *)
                log_err "host preflight: ${id}: --check-host exited ${rc}"
                sed 's/^/    /' "${err}" | head -5
                failed=1
                ;;
        esac
    done < <(_runtime_providers "${PREFIX}/config/runtime.yaml")
    rm -rf "${tmp}"

    [[ ${failed} -eq 0 ]] || die "host preflight failed"
    if [[ ${unmet} -eq 1 ]]; then
        if [[ ${ALLOW_UNMET_HOST} -eq 1 ]]; then
            log_warn "host preflight: continuing (--allow-unmet-host); those providers start up not ready"
            log_info "Once the host is fixed, restart the service (or reboot): providers check the host only at startup."
        else
            log_info "Fix the host (the project's host prep, then any reboot it asks for) and re-run,"
            log_info "or pass --allow-unmet-host to install now and fix the host after."
            die "host preflight: requirements unmet"
        fi
    fi
}

# =============================================================================
# Phase 15: Manifest
# =============================================================================

phase_manifest() {
    local src="${BUNDLE_DIR}/manifest.json"
    if [[ ! -f "${src}" ]]; then
        log_warn "manifest: no manifest.json in bundle"
        return
    fi
    cp "${src}" "${PREFIX}/manifest.json"
    chown "${ANOLIS_USER}:${ANOLIS_USER}" "${PREFIX}/manifest.json"
    log_ok "manifest: written"
}

# Read fields from install.sh's OWN manifest.json (the writer uses
# json.dump(indent=2), so keys are on their own two-space-indented lines) — these
# are NOT general JSON parsers. Empty output on a missing field or legacy bundle.
_manifest_version() {
    # Top-level "version": "..." (indent 2), the runtime version the bundle
    # was assembled at.
    sed -n 's/^  "version": *"\([^"]*\)".*/\1/p' "$1" 2>/dev/null | head -n1
}

_manifest_prefix() {
    # Top-level "prefix": "..." (indent 2). [^"]* keeps it robust to trailing
    # commas and portable across sed implementations.
    sed -n 's/^  "prefix": *"\([^"]*\)".*/\1/p' "$1" 2>/dev/null | head -n1
}

_manifest_telemetry_export_pin() {
    # components.optional.telemetry_export.version, read as JSON, so no
    # provider name and no key order can stand in for it (#538). Prints
    # nothing when there is no pin or the manifest cannot be read. The caller
    # runs this as pin=$(...) under set -e, so it must not fail: without
    # python3 that ended the whole install with exit 127, mid-way (review of
    # #863).
    if command -v python3 >/dev/null 2>&1; then
        python3 -I -c '
import json, sys
try:
    with open(sys.argv[1]) as f:
        v = json.load(f)["components"]["optional"]["telemetry_export"]["version"]
except Exception:
    sys.exit(0)
if isinstance(v, str):
    print(v)
' "$1" 2>/dev/null || true
        return 0
    fi
    # No python3: read the layout `--stage` writes (json.dump, indent 2) by
    # position. "optional" counts only as a key of "components" (indent 4),
    # so a provider of that name (indent 6, under "providers") is not it
    # (review of #900; v0.16.0 read the pin without python3 too).
    awk '
        /^  "components": \{/ { c = 1; next }
        c && /^  \}/ { c = 0 }
        c && /^    "optional": \{/ { o = 1; next }
        o && /^    \}/ { o = 0 }
        o && /^      "telemetry_export": \{/ { t = 1; next }
        t && /^      \}/ { t = 0 }
        t && /^        "version": "[^"]*"/ {
            v = $0
            sub(/^        "version": "/, "", v)
            sub(/".*/, "", v)
            print v
            exit
        }
    ' "$1" 2>/dev/null || true
}

# =============================================================================
# Phase 16: systemd units
# =============================================================================

phase_systemd() {
    local src_dir="${BUNDLE_DIR}/systemd"
    if [[ ! -d "${src_dir}" ]]; then
        log_warn "systemd: no systemd/ in bundle"
        return
    fi

    local installed=0
    for unit_file in "${src_dir}"/*.service; do
        [[ -f "${unit_file}" ]] || continue
        local filename
        filename=$(basename "${unit_file}")
        cp "${unit_file}" "${SYSTEMD_DIR}/${filename}"
        installed=$((installed + 1))
    done

    if [[ ${installed} -eq 0 ]]; then
        log_warn "systemd: no .service files in bundle"
        return
    fi

    systemctl daemon-reload

    # Enable all anolis services
    for unit_file in "${src_dir}"/*.service; do
        [[ -f "${unit_file}" ]] || continue
        local filename
        filename=$(basename "${unit_file}")
        systemctl enable "${filename}" 2>/dev/null || true
    done

    log_ok "systemd: ${installed} units installed and enabled"
}

# =============================================================================
# Phase 16b: telemetry-export service (opt-in, --with-telemetry-export)
# =============================================================================

# The telemetry-export systemd unit. Unquoted heredoc so ${PREFIX} and the user
# expand. Secrets are NOT here — the EnvironmentFile supplies the tokens, which
# the service prefers over any config value (anolishq/anolis#175).
emit_telemetry_unit() {
    cat <<UNIT
[Unit]
Description=Anolis Telemetry Export
After=network.target
# Park in 'failed' after repeated quick failures instead of restarting forever
# — a mis-provisioned service (e.g. tokens set but no InfluxDB yet, #162) would
# otherwise crash-loop every RestartSec and churn journald/flash indefinitely.
StartLimitIntervalSec=300
StartLimitBurst=5

[Service]
Type=simple
User=${ANOLIS_USER}
Group=${ANOLIS_USER}
EnvironmentFile=${TELEMETRY_ENV_FILE}
ExecStart=${PREFIX}/telemetry-export/venv/bin/anolis-telemetry-export --config ${PREFIX}/config/telemetry-export.yaml
Restart=on-failure
RestartSec=5
StandardOutput=journal
StandardError=journal

[Install]
WantedBy=multi-user.target
UNIT
}

# Render the telemetry-export config to <dest>. Emits exactly the contract the
# service's load_config requires — server + influxdb + limits — and deliberately
# no secrets (resolved from the environment). Mirrors the workbench renderer that
# this replaces (anolishq/anolis#175); the limits are the reference defaults.
render_telemetry_config() {
    local dest="$1"
    cat > "${dest}" <<'YAML'
# Anolis Telemetry Export configuration.
# Secrets are NOT stored here — the service reads them from the environment,
# wired via the systemd EnvironmentFile (/etc/anolis/telemetry-export.env):
#   ANOLIS_EXPORT_AUTH_TOKEN    export API auth token (required)
#   ANOLIS_EXPORT_INFLUX_TOKEN  InfluxDB token (required)
server:
  host: 127.0.0.1
  port: 8091
influxdb:
  url: http://127.0.0.1:8086
  org: anolis
  bucket: anolis
limits:
  max_span_seconds: 86400
  max_rows: 50000
  max_response_bytes: 10000000
  max_stream_bytes: 10000000
  max_selector_items: 128
  request_timeout_seconds: 15
  max_request_bytes: 200000
  max_manifest_entries: 10000
  manifest_ttl_seconds: 86400
YAML
}

# Resolve the telemetry-export version (#223/D12). Precedence: profile pin
# (source of truth) > env override > hardcoded fallback. The pin comes from the
# assembled profile online (--project) or from manifest.json offline (--local),
# where the profile is not present.
resolve_telemetry_export_version() {
    local pin=""
    if [[ -n "${ASSEMBLED_TELEMETRY_EXPORT_PIN}" ]]; then
        pin="${ASSEMBLED_TELEMETRY_EXPORT_PIN}"
    elif [[ -f "${BUNDLE_DIR}/manifest.json" ]]; then
        if ! command -v python3 >/dev/null 2>&1; then
            log_info "telemetry-export: no python3; reading the manifest pin by its layout"
            pin=$(_manifest_telemetry_export_pin "${BUNDLE_DIR}/manifest.json")
            # The layout read finds a pin only where --stage writes one. A
            # manifest in another layout read as "no pin" and the default was
            # installed with nothing said (review of #916).
            if [[ -z "${pin}" ]] && grep -q '"telemetry_export"' "${BUNDLE_DIR}/manifest.json" 2>/dev/null; then
                log_warn "telemetry-export: no python3, and could not read the telemetry-export pin from manifest.json (it is not in the layout --stage writes); using ${TELEMETRY_EXPORT_VERSION}. Install python3, or set TELEMETRY_EXPORT_VERSION, to use the bundle's pin."
            fi
        else
            pin=$(_manifest_telemetry_export_pin "${BUNDLE_DIR}/manifest.json")
        fi
    fi
    # Trust the pin only if it is fully a version string (fully anchored so a
    # tampered manifest like "1.2.3; rm -rf /" is rejected, not passed to pip).
    if [[ -n "${pin}" ]]; then
        if [[ "${pin}" =~ ^[${_ASCII_DIGITS}]+\.[${_ASCII_DIGITS}]+\.[${_ASCII_DIGITS}][${_ASCII_ALNUM}.]*$ ]]; then
            if [[ -n "${TELEMETRY_EXPORT_VERSION_ENV}" && "${TELEMETRY_EXPORT_VERSION_ENV}" != "${pin}" ]]; then
                log_warn "telemetry-export: profile pin ${pin} overrides TELEMETRY_EXPORT_VERSION=${TELEMETRY_EXPORT_VERSION_ENV} (D12: profile is source of truth)"
            fi
            TELEMETRY_EXPORT_VERSION="${pin}"
        else
            log_warn "telemetry-export: ignoring malformed telemetry_export pin '${pin}' from manifest; using ${TELEMETRY_EXPORT_VERSION}"
        fi
    fi
}

# Create the telemetry-export venv, or keep the one a previous install made,
# then bring its pip and certifi up to the floor below on every install. A
# kept venv otherwise keeps the CA bundle it was created with: certifi before
# 2026.10.19 trusts emSign roots whose intermediate CA keys are compromised,
# and pip before 26.2.2 vendors that bundle (the eMudhra incident, 2026-10).
# The upgrade only warns on failure, like the rest of this optional phase.
# Returns 1 when the venv cannot be created or populated.
_telemetry_venv_ensure() {
    local venv="$1"
    if [[ ! -x "${venv}/bin/anolis-telemetry-export" ]]; then
        python3 -m venv "${venv}" || {
            log_warn "telemetry-export: venv creation failed — skipped"
            return 1
        }
        # Ambient pip3 would trip PEP-668 (externally-managed) on Bookworm; the
        # venv sidesteps that. Pinned for reproducibility.
        "${venv}/bin/pip" install --quiet "anolis-telemetry-export==${TELEMETRY_EXPORT_VERSION}" || {
            log_warn "telemetry-export: pip install failed — skipped"
            return 1
        }
        log_ok "telemetry-export: installed anolis-telemetry-export==${TELEMETRY_EXPORT_VERSION}"
    else
        log_skip "telemetry-export: venv present (preserved)"
    fi
    if "${venv}/bin/pip" install --quiet --upgrade 'pip>=26.2.2' 'certifi>=2026.10.19'; then
        log_ok "telemetry-export: pip and certifi in the venv are current"
    else
        log_warn "telemetry-export: could not upgrade pip and certifi in ${venv}; its CA bundle may trust compromised emSign roots"
    fi
}

phase_telemetry_export() {
    [[ ${WITH_TELEMETRY_EXPORT} -eq 1 ]] || return 0

    resolve_telemetry_export_version

    local venv="${PREFIX}/telemetry-export/venv"

    # Online-only in v1: the venv is populated from PyPI. Offline (bundled
    # wheels) is tracked separately (anolishq/anolis#100). On the offline
    # --local path with no PyPI reachability, skip rather than fail the install.
    if [[ -n "${LOCAL_PATH}" ]] && ! command -v curl &>/dev/null; then
        log_warn "telemetry-export: curl not found, so PyPI could not be checked — skipped"
        return 0
    fi
    if [[ -n "${LOCAL_PATH}" ]] \
        && ! curl -fsS --connect-timeout 3 https://pypi.org/simple/ &>/dev/null; then
        log_warn "telemetry-export: needs network (online install) — skipped; offline support is anolishq/anolis#100"
        return
    fi

    # python3 -m venv needs the python3-venv package (ensurepip), which install.sh
    # does not otherwise need. Non-fatal — skip the feature if it fails.
    if ! dpkg -s python3-venv &>/dev/null 2>&1; then
        if ! { _apt update -qq && _apt install -y -qq python3-venv; }; then
            log_warn "telemetry-export: could not install python3-venv — skipped"
            return
        fi
    fi

    _telemetry_venv_ensure "${venv}" || return
    chown -R "${ANOLIS_USER}:${ANOLIS_USER}" "${PREFIX}/telemetry-export"

    # Config — skip-if-exists so operator edits (influxdb url/bucket) survive.
    local cfg="${PREFIX}/config/telemetry-export.yaml"
    if [[ -f "${cfg}" ]]; then
        log_skip "telemetry-export: config exists (preserved)"
    else
        render_telemetry_config "${cfg}"
        chown "${ANOLIS_USER}:${ANOLIS_USER}" "${cfg}"
    fi

    # Secrets EnvironmentFile — root-only, outside ${PREFIX}. Preserve an
    # operator/workbench-provided file; always re-assert 0600 root:root.
    install -d -m 755 /etc/anolis
    if [[ ! -f "${TELEMETRY_ENV_FILE}" ]]; then
        cat > "${TELEMETRY_ENV_FILE}" <<'ENV'
# Anolis telemetry-export secrets — read by the systemd unit (EnvironmentFile).
# Populate both, then: sudo systemctl enable --now anolis-telemetry-export.service
ANOLIS_EXPORT_AUTH_TOKEN=
ANOLIS_EXPORT_INFLUX_TOKEN=
ENV
    fi
    chmod 600 "${TELEMETRY_ENV_FILE}"
    chown root:root "${TELEMETRY_ENV_FILE}"

    emit_telemetry_unit > "${SYSTEMD_DIR}/anolis-telemetry-export.service"
    systemctl daemon-reload

    # Start only when both secrets are present — the service hard-fails on empty
    # tokens, so a bare install stays inert (no crash loop) until they are set.
    if [[ ${NO_START} -eq 1 ]]; then
        log_skip "telemetry-export: installed, not started (--no-start)"
    elif grep -qE '^ANOLIS_EXPORT_AUTH_TOKEN=[^[:space:]]' "${TELEMETRY_ENV_FILE}" \
        && grep -qE '^ANOLIS_EXPORT_INFLUX_TOKEN=[^[:space:]]' "${TELEMETRY_ENV_FILE}"; then
        if systemctl enable --now anolis-telemetry-export.service 2>/dev/null; then
            log_ok "telemetry-export: service started"
        else
            log_warn "telemetry-export: failed to start (check: journalctl -u anolis-telemetry-export)"
        fi
    else
        log_info "telemetry-export: installed (inert). Add tokens to ${TELEMETRY_ENV_FILE}, then:"
        log_info "  sudo systemctl enable --now anolis-telemetry-export.service"
    fi
}

# =============================================================================
# Phase: Observability stack (InfluxDB 2.x + Grafana, native apt) — #162
# =============================================================================
# Co-located topology: both services on this device, runtime writes to
# localhost. The separate-host topology stays the compose stack from the
# observability release asset, run on the monitoring host.
#
# Online-only in v1 (vendor apt repos + release asset); offline provisioning
# (mirrored repos / bundled debs) is tracked with #100. Unlike the runtime
# start, these services start even under --no-start: `influx setup` needs a
# running influxd, and storage carries no actuation-safety surface.

# Pure emitters (stdout only) so the bats suite can cover them without root.
emit_grafana_dropin() {
    cat <<EOF
# Managed by anolis install.sh (--with-observability). Do not edit here;
# connection details live in ${GRAFANA_ENV_FILE}.
# The '-' prefix: a missing env file leaves Grafana up (datasource degraded)
# instead of hard-failing the unit — the already-set-up-influx path can
# legitimately lack the file until the operator writes it.
# GF_LOG_LEVEL=warn: Grafana's own log (stdout) at warn and above.
# LogFilterPatterns: the InfluxDB datasource (loggers tsdb.influxdb and
# tsdb.influx_flux) logs every query at debug as JSON on stderr through the
# plugin SDK's logger, which GF_LOG_LEVEL and [log] filters do not reach. A
# dashboard on 5 s refresh wrote ~3000 such lines per 10 min and could evict
# runtime logs (#349). The pattern drops debug JSON lines only, so errors and
# Grafana's own log still reach the journal. Needs systemd 253 or newer.
# GF_SERVER_HTTP_ADDR: 127.0.0.1 unless install.sh ran with
# --with-grafana-network, which binds 0.0.0.0 (Grafana's empty default).
# GF_PLUGINS_PREINSTALL_AUTO_UPDATE=false: Grafana otherwise updates its
# preinstalled plugins in the background after start, and the InfluxDB
# datasource is unregistered while it does (#659). Plugins move with the deb.
[Service]
EnvironmentFile=-${GRAFANA_ENV_FILE}
Environment=GF_LOG_LEVEL=warn
Environment=GF_PLUGINS_PREINSTALL_AUTO_UPDATE=false
Environment=GF_SERVER_HTTP_ADDR=$([[ ${GRAFANA_NETWORK} -eq 1 ]] && echo 0.0.0.0 || echo 127.0.0.1)
LogFilterPatterns=~.@level.:.debug.
EOF
}

# LogFilterPatterns= arrived in systemd 253; older systemd ignores the key, and
# the datasource's debug output then still reaches the journal (#349).
_warn_if_no_log_filter() {
    local ver
    ver=$(systemctl --version 2>/dev/null | awk 'NR == 1 { print $2 }')
    if [[ "${ver}" =~ ^[0-9]+$ ]] && [[ ${ver} -lt 253 ]]; then
        log_warn "observability: systemd ${ver} cannot filter Grafana's datasource debug output (needs 253); an open dashboard will fill the journal"
    fi
}

# True when an existing Grafana drop-in opened Grafana to the network, so a
# re-run without --with-grafana-network can say it went back to loopback.
_grafana_dropin_is_network() {
    grep -qx 'Environment=GF_SERVER_HTTP_ADDR=0.0.0.0' "$1" 2>/dev/null
}

# True when timeout(1) ended a command at its limit of $3 seconds: its status $1
# is 124, or 137 when the command had to be killed. 137 alone is also a kill by
# the kernel, when memory runs out, so the time since $2 (SECONDS) counts too.
_limit_was_over() {
    [[ $1 -eq 124 ]] || [[ $1 -eq 137 && $((SECONDS - $2)) -ge $3 ]]
}

# The influx CLI with its limit. It says on stderr when it ran into that, naming
# the command only. --foreground keeps it in the installer's process group, so
# that Ctrl-C ends it too.
_obs_influx() {
    local rc=0 begun=${SECONDS}
    timeout --foreground -k 5 "${INFLUX_CLI_LIMIT}" influx "$@" || rc=$?
    if _limit_was_over "${rc}" "${begun}" "${INFLUX_CLI_LIMIT}"; then
        log_warn "observability: 'influx $1 $2' took longer than ${INFLUX_CLI_LIMIT} s and was ended" >&2
    fi
    return "${rc}"
}

# InfluxDB's default bind is every interface (:8086). Nothing off the device
# needs it: the runtime and Grafana reach it at ${INFLUX_HOST}.
emit_influxdb_dropin() {
    cat <<EOF
# Managed by anolis install.sh (--with-observability). Do not edit here.
# Co-located topology: the runtime and Grafana are the only clients, so
# InfluxDB listens on loopback only.
[Service]
Environment=INFLUXD_HTTP_BIND_ADDRESS=127.0.0.1:8086
EOF
}

# True when the influxdb unit already runs, or is starting, with every setting of
# the drop-in. Read from the environment of its process, which is the one it got
# at its start: MainPID once it is active, ControlPID, the package's start
# script, until then. Not true when that cannot be read.
_obs_influx_has_dropin() {
    local property pid setting
    for property in MainPID ControlPID; do
        pid=$(systemctl show -p "${property}" --value influxdb 2>/dev/null) || return 1
        [[ "${pid}" =~ ^[1-9][0-9]*$ ]] || continue
        while IFS= read -r setting; do
            grep -qzxF -- "${setting}" "/proc/${pid}/environ" 2>/dev/null || return 1
        done < <(emit_influxdb_dropin | sed -n 's/^Environment=//p')
        return 0
    done
    return 1
}

# What an influxdb that did not get ready wrote since this start, without the
# line that its start script repeats every second.
_obs_influx_start_log() {
    local id
    id=$(systemctl show -p InvocationID --value influxdb 2>/dev/null) || id=""
    [[ "${id}" =~ ^[0-9a-f]{32}$ ]] || return 0
    timeout 10 journalctl "_SYSTEMD_INVOCATION_ID=${id}" --no-pager -o cat 2>/dev/null \
        | grep -v 'unavailable after [0-9]* attempts' | tail -n 15 || true
}

_obs_write_influx_dropin() {
    install -d -m 755 "${INFLUX_DROPIN_DIR}" || return 1
    emit_influxdb_dropin > "${INFLUX_DROPIN_DIR}/anolis.conf" || return 1
    systemctl daemon-reload
}

emit_grafana_env() {
    # $1 = read-scoped InfluxDB token, $2 = Grafana admin password.
    # Grafana expands \${INFLUX_*} in the provisioned datasource yml; the
    # GF_* vars mirror the compose stack's viewer experience. The admin
    # password only takes effect on Grafana's FIRST boot (it seeds the db);
    # afterwards it is inert and the db is authoritative.
    cat <<EOF
# Grafana -> InfluxDB connection (READ-scoped token; never the admin token).
# 0600 root:root — systemd reads this as root and injects it into the
# grafana-server process.
INFLUX_URL=${INFLUX_HOST}
INFLUX_ORG=anolis
INFLUX_BUCKET=anolis
INFLUX_TOKEN=$1
GF_SECURITY_ADMIN_PASSWORD=$2
GF_AUTH_ANONYMOUS_ENABLED=true
GF_AUTH_ANONYMOUS_ORG_ROLE=Viewer
GF_DASHBOARDS_DEFAULT_HOME_DASHBOARD_PATH=/var/lib/grafana/dashboards/signal-history.json
EOF
}

# apt's first `E:` line in $1, the one that names the repo and the cause; the
# last is often only "Some index files failed to download".
_obs_first_apt_error() {
    local line
    line=$(grep -m1 '^E:' <<<"$1" || true)
    printf '%s' "${line:-no E: line in the apt output}"
}

# `apt-get update`, retried (#669). A vendor repo whose index is mid-publish
# fails the update with "Mirror sync in progress?" until its CDN catches up,
# usually within a minute or two. Three attempts, 15 s then 45 s apart: about
# a minute of waiting in all. A repo broken for longer (apt.grafana.com was for
# over an hour on 2026-10-29) is no transient, so the step then fails and says
# why. On failure _OBS_APT_ERROR holds apt's first error line.
_OBS_APT_ATTEMPTS=3
_OBS_APT_ERROR=""
_obs_apt_update() {
    local -a delays=(15 45)
    local attempt out
    for ((attempt = 1; attempt <= _OBS_APT_ATTEMPTS; attempt++)); do
        if out=$(_apt update -qq 2>&1); then
            return 0
        fi
        printf '%s\n' "${out}" >&2
        _OBS_APT_ERROR=$(_obs_first_apt_error "${out}")
        if ((attempt < _OBS_APT_ATTEMPTS)); then
            log_warn "observability: apt-get update failed (attempt ${attempt} of ${_OBS_APT_ATTEMPTS}); retrying in ${delays[attempt - 1]} s"
            sleep "${delays[attempt - 1]}"
        fi
    done
    return 1
}

# Add the InfluxData + Grafana apt repos with dearmored keyrings. Idempotent.
_obs_apt_repos() {
    if ! command -v gpg &>/dev/null; then
        _apt install -y -qq gnupg || return 1
    fi
    install -d -m 755 /etc/apt/keyrings || return 1
    # Keyrings are written via temp+mv: a mid-stream curl failure must not
    # leave a partial .gpg that the [[ -f ]] guard treats as done forever.
    if [[ ! -f /etc/apt/keyrings/influxdata-archive.gpg ]]; then
        if ! curl -fsSL https://repos.influxdata.com/influxdata-archive.key \
            | gpg --dearmor -o /etc/apt/keyrings/influxdata-archive.gpg.tmp; then
            rm -f /etc/apt/keyrings/influxdata-archive.gpg.tmp
            return 1
        fi
        mv /etc/apt/keyrings/influxdata-archive.gpg.tmp /etc/apt/keyrings/influxdata-archive.gpg || return 1
    fi
    if [[ ! -f /etc/apt/sources.list.d/influxdata.list ]]; then
        echo "deb [signed-by=/etc/apt/keyrings/influxdata-archive.gpg] https://repos.influxdata.com/debian stable main" \
            > /etc/apt/sources.list.d/influxdata.list || return 1
    fi
    if [[ ! -f /etc/apt/keyrings/grafana.gpg ]]; then
        if ! curl -fsSL https://apt.grafana.com/gpg.key \
            | gpg --dearmor -o /etc/apt/keyrings/grafana.gpg.tmp; then
            rm -f /etc/apt/keyrings/grafana.gpg.tmp
            return 1
        fi
        mv /etc/apt/keyrings/grafana.gpg.tmp /etc/apt/keyrings/grafana.gpg || return 1
    fi
    if [[ ! -f /etc/apt/sources.list.d/grafana.list ]]; then
        echo "deb [signed-by=/etc/apt/keyrings/grafana.gpg] https://apt.grafana.com stable main" \
            > /etc/apt/sources.list.d/grafana.list || return 1
    fi
    return 0
}

# OBSERVABILITY_RETENTION in seconds, as InfluxDB's setup takes it. Whole weeks,
# days, hours, minutes and seconds, as in 720h or 1d12h; 0 keeps everything.
_obs_retention_seconds() {
    local rest="${OBSERVABILITY_RETENTION}" total=0
    local -A seconds_in=([w]=604800 [d]=86400 [h]=3600 [m]=60 [s]=1)
    if [[ "${rest}" != 0 ]]; then
        [[ "${rest}" =~ ^([0-9]{1,9}[wdhms])+$ ]] || return 1
        while [[ "${rest}" =~ ^([0-9]+)([wdhms])(.*)$ ]]; do
            total=$((total + 10#${BASH_REMATCH[1]} * seconds_in[${BASH_REMATCH[2]}]))
            rest="${BASH_REMATCH[3]}"
        done
    fi
    echo "${total}"
}

# Root's influx CLI config, as `influx setup` writes it. The CLI reads the
# admin token from it, and _obs_mint_from_cli_config recovers a host with it.
_obs_write_cli_config() {
    mkdir -p "${INFLUX_CLI_CONFIG%/*}" && install -m 600 /dev/null "${INFLUX_CLI_CONFIG}" \
        && printf '[default]\n  url = "%s"\n  token = "%s"\n  org = "anolis"\n  active = true\n' \
            "${INFLUX_HOST}" "$1" > "${INFLUX_CLI_CONFIG}"
}

# True when InfluxDB accepts the admin token $1. It says that it is set up as
# soon as the user exists, before the token does, so a setup that is still
# under way gets 12 tries 5 s apart, 115 s at the most. 1 when it refuses the
# token to the end (401, or 403 for a user that is inactive or gone), 2 when
# the last try got no answer to that.
_obs_admin_token_works() {
    local i code
    for i in $(seq 1 12); do
        # On stdin, as an argument shows in `ps` (#96).
        code=$(curl -sS -o /dev/null -w '%{http_code}' --max-time 5 -H @- "${INFLUX_HOST}/api/v2/me" 2>/dev/null \
            <<< "Authorization: Token $1") || code=""
        [[ "${code}" != 200 ]] || return 0
        [[ ${i} -eq 12 ]] || sleep 5
    done
    [[ "${code}" == 401 || "${code}" == 403 ]] && return 1
    return 2
}

# Save the admin password $1 and token $2 of a setup that is about to be sent.
# On the disk, too: a power cut after the request must not leave an InfluxDB
# that has the user, and an empty file.
_obs_save_setup_credentials() {
    install -m 600 -o root -g root /dev/null "${INFLUX_SETUP_FILE}" \
        && printf '%s\n' \
            "# Admin credentials of an InfluxDB setup that install.sh has not finished." \
            "# They may not work. The next --with-observability install goes on with them." \
            "INFLUXDB_ADMIN_PASSWORD=$1" "INFLUXDB_ADMIN_TOKEN=$2" > "${INFLUX_SETUP_FILE}" \
        && sync "${INFLUX_SETUP_FILE}" "${INFLUX_SETUP_FILE%/*}"
}

# What to do when InfluxDB is set up and refuses the saved admin token. The
# install cannot tell these cases apart, so it does none of it.
_obs_unfinished_setup_advice() {
    log_info "  The admin credentials that it sent are kept in ${INFLUX_SETUP_FILE}. What to do:"
    log_info "  - If influxdb works with other credentials, someone else set it up. Delete ${INFLUX_SETUP_FILE}."
    log_info "  - If it was set up just now, that setup can still be under way. Wait some minutes, and run this install again with --with-observability."
    log_info "  - If the token stays refused, that setup has probably stopped halfway. Only if this InfluxDB is new and has no data to keep:"
    log_info "    sudo systemctl stop influxdb, move /var/lib/influxdb away, and run this install again. The data of an InfluxDB 1.x is in that directory too."
}

# Put the admin token $1 in root's influx CLI config when that is missing, or
# has nothing in it, as after a failed write. Anything else may be the
# operator's, such as a login with a cookie.
_obs_keep_cli_config() {
    local text="" line
    local has_it="^[[:space:]]*token[[:space:]]*=[[:space:]]*[\"']$1[\"'][[:space:]]*(#.*)?\$"
    if [[ -e "${INFLUX_CLI_CONFIG}" ]]; then
        text=$(cat "${INFLUX_CLI_CONFIG}" 2>/dev/null) || text="unreadable"
    fi
    if [[ -z "${text//[[:space:]]/}" ]]; then
        _obs_write_cli_config "$1" \
            || log_warn "observability: could not write ${INFLUX_CLI_CONFIG}; the admin token is in ${OBSERVABILITY_ENV_FILE}"
        return 0
    fi
    while IFS= read -r line; do
        [[ ! "${line}" =~ ${has_it} ]] || return 0
    done <<< "${text}"
    log_warn "observability: ${INFLUX_CLI_CONFIG} does not have the admin token of this InfluxDB and was left alone; the token is in ${OBSERVABILITY_ENV_FILE}"
}

# Before a new InfluxDB's credentials replace what observability.env has: keep
# that in a copy, and carry the Grafana password over when Grafana's database
# exists, because Grafana takes a new one on its first boot only.
_obs_keep_recorded_credentials() {
    local copy have="" recorded
    [[ -f "${OBSERVABILITY_ENV_FILE}" && -s "${OBSERVABILITY_ENV_FILE}" ]] || return 0
    for copy in "${OBSERVABILITY_ENV_FILE}".replaced-*; do
        # From an install that got no further.
        ! cmp -s "${OBSERVABILITY_ENV_FILE}" "${copy}" || have="${copy}"
    done
    if [[ -z "${have}" ]]; then
        have="${OBSERVABILITY_ENV_FILE}.replaced-$(date -u +%Y%m%dT%H%M%SZ)"
        if ! { install -m 600 -o root -g root /dev/null "${have}" && cat "${OBSERVABILITY_ENV_FILE}" > "${have}" \
            && sync "${have}" "${have%/*}"; }; then
            rm -f "${have}"
            log_warn "observability: could not copy ${OBSERVABILITY_ENV_FILE}, which a new InfluxDB's credentials would replace; they are kept in ${INFLUX_SETUP_FILE}"
            return 1
        fi
    fi
    log_info "observability: a copy of the credentials recorded before is in ${have}"
    recorded=$(_obs_env_value GRAFANA_ADMIN_PASSWORD)
    if [[ -f "${GRAFANA_DB}" && -n "${recorded}" ]]; then
        _OBS_GRAFANA_PW="${recorded}"
    fi
}

# Record a new InfluxDB's credentials: admin password $1 and token $2, write
# token $3, read token $4, Grafana password $5. Written beside observability.env
# (0600 root:root before the secrets land) and moved into place, so that it is
# the earlier one or the whole new one, whatever happens.
_obs_record_credentials() {
    local new="${OBSERVABILITY_ENV_FILE}.new"
    if ! { install -m 600 -o root -g root /dev/null "${new}" \
        && printf '%s\n' \
            "# InfluxDB admin credentials + scoped tokens, generated by install.sh." \
            "# The runtime uses the write token; Grafana/telemetry-export the read token." \
            "INFLUXDB_ADMIN_USERNAME=admin" \
            "INFLUXDB_ADMIN_PASSWORD=$1" \
            "INFLUXDB_ADMIN_TOKEN=$2" \
            "INFLUXDB_WRITE_TOKEN=$3" \
            "INFLUXDB_READ_TOKEN=$4" \
            "GRAFANA_ADMIN_PASSWORD=$5" > "${new}" \
        && sync "${new}" && mv -f "${new}" "${OBSERVABILITY_ENV_FILE}"; }; then
        rm -f "${new}"
        log_warn "observability: could not write ${OBSERVABILITY_ENV_FILE}; the admin credentials are kept in ${INFLUX_SETUP_FILE}"
        return 1
    fi
}

# The last steps of a setup, from what observability.env has: Grafana's file,
# the runtime's token and telemetry-export's, and then the saved credentials go. An install that stopped before the end starts here again.
# `replace`, because this is a fresh InfluxDB: any token that the runtime has
# belongs to a wiped instance and is guaranteed dead.
_obs_finish_setup() {
    local read_token file files=("${OBSERVABILITY_ENV_FILE}" "${OBSERVABILITY_ENV_FILE%/*}")
    read_token=$(_obs_env_value INFLUXDB_READ_TOKEN)
    if ! { install -m 600 -o root -g root /dev/null "${GRAFANA_ENV_FILE}" \
        && emit_grafana_env "${read_token}" "$(_obs_env_value GRAFANA_ADMIN_PASSWORD)" >> "${GRAFANA_ENV_FILE}"; }; then
        log_warn "observability: could not write ${GRAFANA_ENV_FILE}; the admin credentials are kept in ${INFLUX_SETUP_FILE}"
        return 1
    fi
    if ! _obs_wire_tokens "$(_obs_env_value INFLUXDB_WRITE_TOKEN)" "${read_token}" replace; then
        log_warn "observability: the admin credentials are kept in ${INFLUX_SETUP_FILE}"
        return 1
    fi
    for file in "${GRAFANA_ENV_FILE}" "${RUNTIME_ENV_FILE}" "${TELEMETRY_ENV_FILE}"; do
        [[ ! -f "${file}" ]] || files+=("${file}")
    done
    if ! sync "${files[@]}"; then
        log_warn "observability: could not put ${OBSERVABILITY_ENV_FILE} and the files with its tokens on the disk; the admin credentials are kept in ${INFLUX_SETUP_FILE}"
        return 1
    fi
    # Only when it runs. Also for a token that an install set before it stopped.
    if [[ "$(_obs_env_value ANOLIS_EXPORT_INFLUX_TOKEN "${TELEMETRY_ENV_FILE}")" == "${read_token}" ]] \
        && ! systemctl try-restart anolis-telemetry-export.service 2>/dev/null; then
        log_warn "observability: could not restart anolis-telemetry-export, which needs its new token: sudo systemctl restart anolis-telemetry-export"
    fi
    rm -f "${INFLUX_SETUP_FILE}"
    log_ok "observability: influxdb bootstrapped (org anolis, bucket anolis, retention ${OBSERVABILITY_RETENTION})"
}

# Set a fresh InfluxDB up. The caller's admin_pw and admin_token are sent when an
# earlier install saved them, so that one still on its way makes no difference,
# and filled otherwise. Succeeds once InfluxDB accepts the token.
_obs_send_setup() {
    # Both checked before InfluxDB changes, as `influx setup` did.
    local retention
    if ! retention=$(_obs_retention_seconds); then
        log_warn "observability: OBSERVABILITY_RETENTION='${OBSERVABILITY_RETENTION}' is not a duration such as 720h, 30d or 0 (keep everything)"
        return 1
    fi
    if [[ -e "${INFLUX_CLI_CONFIG}" ]]; then
        log_warn "observability: ${INFLUX_CLI_CONFIG} is left from another InfluxDB instance; move it away and run this again"
        return 1
    fi

    if [[ -z "${admin_token}" ]]; then
        if ! { admin_pw=$(_generate_api_token) && admin_token=$(_generate_api_token) \
            && _obs_save_setup_credentials "${admin_pw}" "${admin_token}"; }; then
            log_warn "observability: could not save the admin credentials in ${INFLUX_SETUP_FILE} — influxdb was not set up"
            return 1
        fi
    fi

    # The request `influx setup` makes, sent by curl from stdin: the CLI takes
    # the admin password only as an argument, where `ps` shows it (#96). Every
    # value is generated here or checked above, so none needs escaping.
    # influxd reports /health OK before its KV/onboarding store is ready for
    # setup on a cold data dir (first boot), so the call can transiently fail
    # even though the health-gate above passed. Retry with a short backoff;
    # capture output so a genuine failure is diagnosable rather than masked.
    # No request is sent after INFLUX_SETUP_TRY_FOR seconds, so this ends after
    # 187 s at the most: 120, and a last round of 60 + 5 + 2.
    local i setup_out said_no=0 started=${SECONDS}
    for i in $(seq 1 10); do
        setup_out=$(curl -sS --fail-with-body --max-time "${INFLUX_SETUP_LIMIT}" -H 'Content-Type: application/json' --data-binary @- \
            "${INFLUX_HOST}/api/v2/setup" 2>&1 \
            <<< "{\"username\":\"admin\",\"password\":\"${admin_pw}\",\"token\":\"${admin_token}\",\"org\":\"anolis\",\"bucket\":\"anolis\",\"retentionPeriodSeconds\":${retention}}") \
            && return 0
        # A no after a failed request means that one of them was carried out,
        # or is under way.
        curl -fsS --max-time 5 "${INFLUX_HOST}/api/v2/setup" 2>/dev/null | grep -q '"allowed": *false' && { said_no=1; break; }
        sleep 2
        [[ $((SECONDS - started)) -lt ${INFLUX_SETUP_TRY_FOR} ]] || break
    done
    # Scrub the generated admin secrets before logging, in case InfluxDB
    # repeats the request in an error.
    local safe_err="${setup_out//${admin_pw}/***}"
    safe_err="${safe_err//${admin_token}/***}"
    if [[ ${said_no} -eq 1 ]]; then
        _obs_admin_token_works "${admin_token}" && return 0
        log_warn "observability: influxdb says that it is set up, but did not accept the new admin token. The setup request ended with: ${safe_err}"
        _obs_unfinished_setup_advice
    else
        log_warn "observability: influxdb setup failed after retries: ${safe_err}"
        log_info "  The admin credentials are kept in ${INFLUX_SETUP_FILE}. Run this install again with --with-observability in a few minutes: it goes on from there."
    fi
    return 1
}

# Bootstrap a FRESH InfluxDB instance: non-interactive setup (org/bucket at
# the pinned retention, generated admin credentials), then two scoped tokens —
# write-only for the runtime, read-only for Grafana/telemetry-export. An
# already-set-up instance is left entirely alone (the operator owns it).
_obs_setup_influx() {
    local i
    for i in $(seq 1 15); do
        curl -fsS --max-time 5 "${INFLUX_HOST}/health" &>/dev/null && break
        if [[ ${i} -eq 15 ]]; then
            log_warn "observability: influxdb did not come up on ${INFLUX_HOST}"
            log_info "  See why: sudo journalctl -u influxdb --no-pager -n 50"
            log_info "  To start it over: sudo systemctl restart influxdb. Then run this install again with --with-observability."
            return 1
        fi
        sleep 2
    done

    # Only a clear yes or no counts (#1241): influxd 2.10 answers /health and
    # /ready before its API, which gives a 503 until then. Ten tries of at most
    # 5 s, 2 s apart: 68 s at the most, after at most 103 s in the loop above.
    local answer last
    for i in $(seq 1 10); do
        if answer=$(curl -fsS --max-time 5 "${INFLUX_HOST}/api/v2/setup" 2>/dev/null); then
            answer="${answer//[[:space:]]/}"
            [[ "${answer}" == '{"allowed":true}' || "${answer}" == '{"allowed":false}' ]] && break
            last="an answer that is neither yes nor no"
        else
            last="curl exit status $?"
        fi
        if [[ ${i} -eq 10 ]]; then
            log_warn "observability: influxdb did not say whether it is already set up (last try: ${last}) — nothing was changed in it, and Grafana was not provisioned in this run"
            log_info "  See why: sudo systemctl status influxdb; sudo journalctl -u influxdb --no-pager -n 50"
            log_info "  Once influxdb answers, run this install again with --with-observability to finish this step."
            return 1
        fi
        sleep 2
    done

    # What an earlier install saved and did not finish.
    local admin_pw admin_token setup_ok=0 works=0
    if [[ -f "${INFLUX_SETUP_FILE}" ]] \
        && ! { chmod 600 "${INFLUX_SETUP_FILE}" && chown root:root "${INFLUX_SETUP_FILE}"; }; then
        log_warn "observability: could not close ${INFLUX_SETUP_FILE} to all but root"
        return 1
    fi
    admin_pw=$(_obs_env_value INFLUXDB_ADMIN_PASSWORD "${INFLUX_SETUP_FILE}")
    admin_token=$(_obs_env_value INFLUXDB_ADMIN_TOKEN "${INFLUX_SETUP_FILE}")
    if ! [[ "${admin_pw}:${admin_token}" =~ ^[0-9a-f]{64}:[0-9a-f]{64}$ ]]; then
        admin_pw="" admin_token=""
    fi

    if [[ "${answer}" == '{"allowed":false}' ]]; then
        if [[ -z "${admin_token}" ]]; then
            if [[ -s "${INFLUX_SETUP_FILE}" ]]; then
                # Damaged since it was sent: what is left may be the only way in.
                log_warn "observability: ${INFLUX_SETUP_FILE} is not whole, and was kept. Its password may still log in as admin; delete it if influxdb works with other credentials"
            elif [[ -e "${INFLUX_SETUP_FILE}" ]]; then
                rm -f "${INFLUX_SETUP_FILE}"
                log_info "observability: removed ${INFLUX_SETUP_FILE}, which was empty"
            fi
        else
            log_info "observability: checking the InfluxDB setup that an earlier install did not finish"
            # It may still be under way: InfluxDB is not always restarted above.
            works=0
            _obs_admin_token_works "${admin_token}" || works=$?
            if [[ ${works} -eq 2 ]]; then
                log_warn "observability: influxdb did not say whether it accepts the admin token in ${INFLUX_SETUP_FILE} — Grafana was not provisioned in this run"
                log_info "  Once influxdb answers, run this install again with --with-observability to finish this step."
                return 1
            elif [[ ${works} -eq 1 ]]; then
                log_warn "observability: influxdb is set up, but does not accept the admin token in ${INFLUX_SETUP_FILE}"
                _obs_unfinished_setup_advice
            elif [[ "$(_obs_env_value INFLUXDB_ADMIN_TOKEN)" == "${admin_token}" \
                && -n "$(_obs_env_value INFLUXDB_WRITE_TOKEN)" && -n "$(_obs_env_value INFLUXDB_READ_TOKEN)" ]]; then
                # Recorded, but not known to have gone any further.
                _obs_keep_cli_config "${admin_token}"
                _obs_finish_setup
                return
            else
                setup_ok=1
            fi
        fi
        if [[ ${setup_ok} -eq 0 ]]; then
            log_skip "observability: influxdb already set up — bucket/tokens left alone"
            _obs_reuse_credentials "${works}"
            return
        fi
    fi

    if [[ ${setup_ok} -eq 0 ]]; then
        _obs_send_setup || return 1
    fi
    # Before tokens are made that a failure here would leave unused.
    _obs_keep_recorded_credentials || return 1
    _obs_keep_cli_config "${admin_token}"

    # INFLUX_TOKEN rather than --token, for the same reason as above.
    local bucket_id write_token read_token
    bucket_id=$(INFLUX_TOKEN="${admin_token}" _obs_influx bucket list --host "${INFLUX_HOST}" --name anolis --hide-headers | awk '{print $1}')
    [[ -n "${bucket_id}" ]] || { log_warn "observability: could not resolve bucket id"; return 1; }
    write_token=$(INFLUX_TOKEN="${admin_token}" _obs_influx auth create --host "${INFLUX_HOST}" --org anolis \
        --write-bucket "${bucket_id}" --description "anolis-runtime telemetry write" --json \
        | grep -o '"token": *"[^"]*"' | cut -d'"' -f4)
    read_token=$(INFLUX_TOKEN="${admin_token}" _obs_influx auth create --host "${INFLUX_HOST}" --org anolis \
        --read-bucket "${bucket_id}" --description "anolis grafana/export read" --json \
        | grep -o '"token": *"[^"]*"' | cut -d'"' -f4)
    [[ -n "${write_token}" && -n "${read_token}" ]] || { log_warn "observability: token creation failed"; return 1; }

    _obs_record_credentials "${admin_pw}" "${admin_token}" "${write_token}" "${read_token}" "${_OBS_GRAFANA_PW}" \
        || return 1
    _obs_finish_setup
}

# Hand the scoped tokens to their consumers. $3 = replace overwrites the
# runtime's INFLUXDB_TOKEN; anything else sets it only when it is missing or
# blank, so a reinstall does not undo a token the operator rotated. It is the
# same for telemetry-export's read token, but replace leaves one alone that no
# install recorded (#1255). Fails, with a warning, when a file cannot be written.
_obs_wire_tokens() {
    local write_token="$1" read_token="$2" mode="${3:-}" export_token copy

    # config.cpp reads INFLUXDB_TOKEN from the environment when the yaml
    # carries no token.
    if [[ -f "${RUNTIME_ENV_FILE}" && -n "${write_token}" ]] \
        && { [[ "${mode}" == replace ]] || ! grep -q '^INFLUXDB_TOKEN=.' "${RUNTIME_ENV_FILE}"; }; then
        if ! { sed -i '/^INFLUXDB_TOKEN=/d' "${RUNTIME_ENV_FILE}" \
            && echo "INFLUXDB_TOKEN=${write_token}" >> "${RUNTIME_ENV_FILE}"; }; then
            log_warn "observability: could not write ${RUNTIME_ENV_FILE}"
            return 1
        fi
        log_ok "observability: runtime write token set in ${RUNTIME_ENV_FILE}"
    fi

    # Fill the telemetry-export read token if the service is installed inert.
    [[ -f "${TELEMETRY_ENV_FILE}" && -n "${read_token}" ]] || return 0
    export_token=$(_obs_env_value ANOLIS_EXPORT_INFLUX_TOKEN "${TELEMETRY_ENV_FILE}")
    if [[ "${mode}" == replace && -n "${export_token}" && "${export_token}" != "${read_token}" ]]; then
        # _obs_keep_recorded_credentials copied what an install recorded before.
        for copy in "${OBSERVABILITY_ENV_FILE}".replaced-*; do
            [[ "$(_obs_env_value INFLUXDB_READ_TOKEN "${copy}")" != "${export_token}" ]] || export_token=""
        done
        if [[ -n "${export_token}" ]]; then
            log_warn "observability: the token in ${TELEMETRY_ENV_FILE} was left alone, because no install recorded it. This InfluxDB is new and does not know it"
            log_info "  Unless telemetry-export reads another InfluxDB, set ANOLIS_EXPORT_INFLUX_TOKEN there to INFLUXDB_READ_TOKEN from ${OBSERVABILITY_ENV_FILE}, then: sudo systemctl restart anolis-telemetry-export"
        fi
    fi
    if [[ -z "${export_token}" ]] && grep -q '^ANOLIS_EXPORT_INFLUX_TOKEN=' "${TELEMETRY_ENV_FILE}"; then
        # The script goes to sed on stdin: its arguments show in `ps` (#96).
        if ! sed -i -f - "${TELEMETRY_ENV_FILE}" <<< "s|^ANOLIS_EXPORT_INFLUX_TOKEN=.*|ANOLIS_EXPORT_INFLUX_TOKEN=${read_token}|"; then
            log_warn "observability: could not write ${TELEMETRY_ENV_FILE}"
            return 1
        fi
        log_ok "observability: telemetry-export read token filled in ${TELEMETRY_ENV_FILE}"
    fi
}

# The last value of $1 in observability.env, or in the file $2, empty when
# absent.
_obs_env_value() {
    local file="${2:-${OBSERVABILITY_ENV_FILE}}"
    [[ -f "${file}" ]] || return 0
    sed -n "s/^$1=//p" "${file}" | tail -n 1
}

# Mint a write and a read token for an instance whose recorded tokens are gone,
# with the admin token in root's influx CLI config, and record them in
# observability.env. The CLI reads that token from the config itself
# (--configs-path), so it is never on a command line, and nothing the CLI
# prints is repeated. Fails, naming what is missing, without the config.
_obs_mint_from_cli_config() {
    local bucket_id write_token read_token
    if [[ ! -f "${INFLUX_CLI_CONFIG}" ]]; then
        log_err "observability: influxdb is already set up, but its tokens are gone (none in ${OBSERVABILITY_ENV_FILE}) and there is no influx CLI config at ${INFLUX_CLI_CONFIG} to mint new ones with — Grafana not provisioned"
        log_info "That config holds the instance's admin token; without it, new tokens need the instance's admin credentials."
        return 1
    fi
    log_info "observability: influxdb is set up but its tokens are gone; minting new ones with ${INFLUX_CLI_CONFIG}"
    bucket_id=$(_obs_influx bucket list --configs-path "${INFLUX_CLI_CONFIG}" --host "${INFLUX_HOST}" \
        --name anolis --hide-headers 2>/dev/null | awk '{print $1}') || bucket_id=""
    if [[ -z "${bucket_id}" ]]; then
        log_err "observability: could not find the anolis bucket with ${INFLUX_CLI_CONFIG} — Grafana not provisioned"
        return 1
    fi
    write_token=$(_obs_influx auth create --configs-path "${INFLUX_CLI_CONFIG}" --host "${INFLUX_HOST}" --org anolis \
        --write-bucket "${bucket_id}" --description "anolis-runtime telemetry write" --json 2>/dev/null \
        | grep -o '"token": *"[^"]*"' | cut -d'"' -f4) || write_token=""
    read_token=$(_obs_influx auth create --configs-path "${INFLUX_CLI_CONFIG}" --host "${INFLUX_HOST}" --org anolis \
        --read-bucket "${bucket_id}" --description "anolis grafana/export read" --json 2>/dev/null \
        | grep -o '"token": *"[^"]*"' | cut -d'"' -f4) || read_token=""
    if [[ -z "${write_token}" || -z "${read_token}" ]]; then
        log_err "observability: influx auth create failed with ${INFLUX_CLI_CONFIG} — Grafana not provisioned"
        return 1
    fi

    # Created 0600 before the secrets land, or locked down if one is there.
    if [[ -f "${OBSERVABILITY_ENV_FILE}" ]]; then
        chmod 600 "${OBSERVABILITY_ENV_FILE}" && chown root:root "${OBSERVABILITY_ENV_FILE}" || return 1
    else
        install -m 600 -o root -g root /dev/null "${OBSERVABILITY_ENV_FILE}" || return 1
    fi
    {
        echo "# Scoped tokens minted by install.sh from ${INFLUX_CLI_CONFIG} (#514)."
        echo "# The runtime uses the write token; Grafana/telemetry-export the read token."
        echo "INFLUXDB_WRITE_TOKEN=${write_token}"
        echo "INFLUXDB_READ_TOKEN=${read_token}"
    } >> "${OBSERVABILITY_ENV_FILE}" || return 1
    log_ok "observability: minted new write and read tokens, recorded in ${OBSERVABILITY_ENV_FILE}"
}

# InfluxDB is already set up, so no token can be minted without its admin
# token. Reuse the scoped tokens recorded when install.sh set it up, which the
# uninstall keeps for as long as it keeps the instance (#469). An instance
# with neither observability.env nor a Grafana env file is refused: carrying
# on would start Grafana and the runtime with no token.
_obs_reuse_credentials() {
    local write_token read_token grafana_pw
    write_token=$(_obs_env_value INFLUXDB_WRITE_TOKEN)
    read_token=$(_obs_env_value INFLUXDB_READ_TOKEN)
    grafana_pw=$(_obs_env_value GRAFANA_ADMIN_PASSWORD)

    if [[ -z "${read_token}" ]]; then
        # Operator-run instance: they wrote the Grafana env file themselves.
        [[ -f "${GRAFANA_ENV_FILE}" ]] && return 0
        # An uninstall by an earlier install.sh deleted them and kept the
        # instance, and the CLI config with it: mint new ones (#514).
        _obs_mint_from_cli_config || return 1
        write_token=$(_obs_env_value INFLUXDB_WRITE_TOKEN)
        read_token=$(_obs_env_value INFLUXDB_READ_TOKEN)
    fi

    if [[ ! -f "${GRAFANA_ENV_FILE}" ]]; then
        install -m 600 -o root -g root /dev/null "${GRAFANA_ENV_FILE}" || return 1
        emit_grafana_env "${read_token}" "${grafana_pw:-${_OBS_GRAFANA_PW}}" >> "${GRAFANA_ENV_FILE}" || return 1
        # A password made here goes where the summary says to find it. The
        # operator wrote this file by hand, so lock it down first.
        if [[ -z "${grafana_pw}" ]]; then
            chmod 600 "${OBSERVABILITY_ENV_FILE}" || return 1
            chown root:root "${OBSERVABILITY_ENV_FILE}" || return 1
            echo "GRAFANA_ADMIN_PASSWORD=${_OBS_GRAFANA_PW}" >> "${OBSERVABILITY_ENV_FILE}" || return 1
            _obs_reset_grafana_admin_pw "${_OBS_GRAFANA_PW}"
        fi
        log_ok "observability: ${GRAFANA_ENV_FILE} restored from ${OBSERVABILITY_ENV_FILE}"
    fi
    # InfluxDB refused the admin token ($1 is 1), so this one may not work
    # either: a blank one in telemetry-export's file stays blank (#1255).
    [[ "${1:-0}" -eq 0 ]] || read_token=""
    _obs_wire_tokens "${write_token}" "${read_token}"
    return 0
}

# Grafana applies GF_SECURITY_ADMIN_PASSWORD on its first boot only, so a
# password made now for a grafana.db that survived is set in the database too
# (#514). It goes on stdin, never on a command line. grafana-server is
# restarted after this, as on every observability run.
_obs_reset_grafana_admin_pw() {
    local pw="$1"
    [[ -f "${GRAFANA_DB}" ]] || return 0
    if printf '%s' "${pw}" | "${GRAFANA_BIN}" cli --homepath /usr/share/grafana --config /etc/grafana/grafana.ini \
        admin reset-admin-password --password-from-stdin >/dev/null 2>&1; then
        log_ok "observability: Grafana's admin password set to the one recorded in ${OBSERVABILITY_ENV_FILE}"
    else
        _OBS_GRAFANA_PW_UNKNOWN=1
        log_warn "observability: could not reset Grafana's admin password; GRAFANA_ADMIN_PASSWORD in ${OBSERVABILITY_ENV_FILE} may not log in"
    fi
}

# Install dashboards + provisioning from the release observability asset at
# the installed runtime's version, and wire the Grafana service environment.
_obs_provision_grafana() {
    local ver
    ver=$("${PREFIX}/bin/anolis-runtime" --version 2>/dev/null | grep -oE '[0-9]+\.[0-9]+\.[0-9]+' | head -1)
    [[ -n "${ver}" ]] || { log_warn "observability: could not determine runtime version for the dashboard asset"; return 1; }

    # Refresh on every run: dashboards/provisioning are release artifacts, not
    # operator-owned files (UI edits live in Grafana's db, not here).
    # Fetched inline, NOT via _stage_fetch — that helper exit-1s on failure,
    # which would abort the whole install after the runtime is already
    # provisioned; this optional phase must only ever warn-skip.
    local tmp asset
    asset="anolis-${ver}-observability.tar.gz"
    tmp=$(mktemp -d) || return 1
    if ! _github_curl -fsSL -o "${tmp}/${asset}" \
        "https://github.com/anolishq/anolis/releases/download/v${ver}/${asset}"; then
        log_warn "observability: could not download ${asset} (unreleased dev version, or GitHub unreachable)"
        rm -rf "${tmp}"
        return 1
    fi
    # Check it against the release's SHA256SUMS (#408). The helper dies on a
    # mismatch; the subshell turns that into a skip that keeps the old copy.
    if ! ( _stage_verify_sha256 anolishq/anolis "v${ver}" "${asset}" "${tmp}" ); then
        log_err "observability: ${asset} failed verification; dashboards not updated"
        rm -rf "${tmp}"
        return 1
    fi
    # Extract to the temp dir first — a corrupt download must not destroy the
    # previously provisioned copy.
    install -d "${tmp}/extract" || { rm -rf "${tmp}"; return 1; }
    if ! tar -xzf "${tmp}/${asset}" -C "${tmp}/extract"; then
        log_warn "observability: ${asset} is not a valid tarball"
        rm -rf "${tmp}"
        return 1
    fi
    rm -rf "${PREFIX}/observability"
    mv "${tmp}/extract" "${PREFIX}/observability" || { rm -rf "${tmp}"; return 1; }
    rm -rf "${tmp}"

    # The datasource yml must be the env-templated form (assets >= the same
    # release that carries this phase). A hardcoded pre-templating asset
    # would silently point Grafana at a dead host/token.
    if ! grep -q 'INFLUX_URL' "${PREFIX}/observability/grafana/provisioning/datasources/influxdb.yml"; then
        log_warn "observability: asset datasource is not env-templated (pre-#162 asset?) — Grafana panels will not connect"
    fi

    install -d -m 755 /var/lib/grafana/dashboards || return 1
    install -m 644 "${PREFIX}"/observability/grafana/dashboards/*.json /var/lib/grafana/dashboards/ || return 1
    install -d -m 755 /etc/grafana/provisioning/datasources /etc/grafana/provisioning/dashboards || return 1
    install -m 644 "${PREFIX}/observability/grafana/provisioning/datasources/influxdb.yml" /etc/grafana/provisioning/datasources/ || return 1
    install -m 644 "${PREFIX}/observability/grafana/provisioning/dashboards/default.yml" /etc/grafana/provisioning/dashboards/ || return 1

    install -d -m 755 "${GRAFANA_DROPIN_DIR}" || return 1
    if [[ ${GRAFANA_NETWORK} -eq 0 ]] && _grafana_dropin_is_network "${GRAFANA_DROPIN_DIR}/anolis.conf"; then
        _OBS_GRAFANA_WAS_NETWORK=1
    fi
    emit_grafana_dropin > "${GRAFANA_DROPIN_DIR}/anolis.conf" || return 1
    _warn_if_no_log_filter
    systemctl daemon-reload
    return 0
}

phase_observability() {
    [[ ${WITH_OBSERVABILITY} -eq 1 ]] || return 0

    if ! command -v apt-get &>/dev/null || ! command -v systemctl &>/dev/null; then
        log_warn "observability: apt/systemd not available — skipped"
        return 0
    fi
    if ! command -v curl &>/dev/null; then
        log_warn "observability: curl not found — skipped"
        return 0
    fi
    if ! curl -fsS --connect-timeout 3 https://repos.influxdata.com/influxdata-archive.key &>/dev/null \
        || ! curl -fsS --connect-timeout 3 https://apt.grafana.com/gpg.key &>/dev/null; then
        log_warn "observability: vendor apt repos unreachable (offline?) — skipped"
        log_info "  The runtime install is unaffected; re-run with --with-observability once online."
        return 0
    fi

    _obs_apt_repos || { log_warn "observability: apt repo setup failed — skipped"; return 0; }

    local installed=0
    if ! dpkg -s influxdb2 &>/dev/null || ! dpkg -s influxdb2-cli &>/dev/null || ! dpkg -s grafana &>/dev/null; then
        log_info "observability: installing influxdb2 + grafana (this can take a few minutes)"
        if ! _obs_apt_update; then
            log_warn "observability: apt-get update failed after ${_OBS_APT_ATTEMPTS} attempts: ${_OBS_APT_ERROR} — skipped"
            log_info "  The runtime install is unaffected; re-run with --with-observability later."
            return 0
        fi
        local install_out
        if ! install_out=$(_apt install -y -qq influxdb2 influxdb2-cli grafana 2>&1); then
            printf '%s\n' "${install_out}" >&2
            log_warn "observability: apt-get install failed: $(_obs_first_apt_error "${install_out}") — skipped"
            return 0
        fi
        printf '%s\n' "${install_out}"
        installed=1
    else
        log_skip "observability: influxdb2 + grafana already installed"
    fi

    # Grafana admin password: generated once here so both the operator file
    # and the Grafana env agree; only Grafana's first boot consumes it (an
    # existing grafana.db keeps its own password — observability.env records
    # what was offered, not necessarily what the db holds).
    _OBS_GRAFANA_PW=$(_generate_api_token) || { log_warn "observability: secret generation failed — skipped"; return 0; }

    # A running influxd keeps the bind address it read at start, so one from
    # before the drop-in is restarted, or a re-run over an older install would
    # leave :8086 open. One that has it is not: with a large database the start
    # can take longer than the limit, and every run would begin it again. For
    # one that is still starting, `start` waits for that start.
    _obs_write_influx_dropin || { log_warn "observability: could not write the influxdb drop-in — skipped"; return 0; }
    local how=restart started=0 begun line lines
    if [[ ${installed} -eq 0 ]] && _obs_influx_has_dropin; then
        how=start
    fi
    log_info "observability: waiting for influxdb to start (up to $((INFLUX_START_LIMIT / 60)) min)"
    begun=${SECONDS}
    { systemctl enable influxdb && timeout --foreground -k 5 "${INFLUX_START_LIMIT}" systemctl "${how}" influxdb; } 2>/dev/null || started=$?
    if _limit_was_over "${started}" "${begun}" "${INFLUX_START_LIMIT}"; then
        log_warn "observability: influxdb was not ready after $((INFLUX_START_LIMIT / 60)) min — skipped"
        lines=$(_obs_influx_start_log)
        if [[ -n "${lines}" ]]; then
            log_info "  The last it wrote:"
            while IFS= read -r line; do log_info "    ${line}"; done <<< "${lines}"
        else
            log_info "  See what it wrote: sudo journalctl -u influxdb --no-pager | grep -v 'unavailable after'"
        fi
        log_info "  If influxd has stopped there, fix that, and then: sudo systemctl restart influxdb"
        if _obs_influx_has_dropin; then
            log_info "  If not, it is still starting. This install did not stop it, and the next one will not begin it again."
        else
            log_info "  If not, it is still starting, and this install did not stop it. The next install will start it over, unless its process has the settings in ${INFLUX_DROPIN_DIR}/anolis.conf; /etc/default/influxdb2 can override them."
        fi
        log_info "  Once 'systemctl is-active influxdb' says active, run this install again with --with-observability to finish this step."
        return 0
    elif [[ ${started} -ne 0 ]]; then
        log_warn "observability: failed to start influxdb"
        return 0
    fi
    _obs_setup_influx || return 0
    _OBS_INFLUX_READY=1
    _obs_provision_grafana || { log_warn "observability: grafana provisioning failed — grafana-server NOT enabled/started"; return 0; }
    # Restart, not `enable --now`: a running grafana-server keeps the drop-in,
    # env file and datasource it read at start, and starting it is a no-op.
    { systemctl enable grafana-server && systemctl restart grafana-server; } 2>/dev/null \
        || { log_warn "observability: failed to start grafana"; return 0; }
    # The drop-in is written and grafana-server restarted with it: only now
    # does the summary report the bind (#351).
    _OBS_GRAFANA_BIND_APPLIED=1

    local i
    for i in $(seq 1 15); do
        if curl -fsS --max-time 5 http://127.0.0.1:3000/api/health &>/dev/null; then
            log_ok "observability: influxdb (:8086) and grafana (:3000) up"
            return 0
        fi
        sleep 2
    done
    log_warn "observability: grafana health check timed out (check: journalctl -u grafana-server)"
    return 0
}

# =============================================================================
# Phase 17: Hostname
# =============================================================================

phase_hostname() {
    # Skip on x86_64 (dev machines)
    if [[ "${ARCH}" == "x86_64" ]]; then
        log_skip "hostname: skipped on x86_64"
        return
    fi

    local serial_file="/sys/firmware/devicetree/base/serial-number"
    if [[ ! -f "${serial_file}" ]]; then
        log_warn "hostname: no serial number found (skipping)"
        return
    fi

    local serial
    serial=$(tr -d '\0' < "${serial_file}")
    local suffix="${serial: -8}"
    local new_hostname="anolis-${suffix}"
    local current_hostname
    current_hostname=$(hostname)

    if [[ "${current_hostname}" == "${new_hostname}" ]]; then
        # The hostname is already right, but /etc/hosts may not be: a device
        # renamed by an install.sh predating the /etc/hosts fix has the new name
        # and no matching hosts entry, so it cannot resolve itself. Repair that
        # here rather than returning early — this is the state every already-
        # provisioned device is in.
        _update_etc_hosts "${new_hostname}"
        log_skip "hostname: already ${new_hostname}"
        return
    fi

    hostnamectl set-hostname "${new_hostname}" 2>/dev/null || {
        # Fallback for systems without hostnamectl
        echo "${new_hostname}" > /etc/hostname
        hostname "${new_hostname}"
    }
    _update_etc_hosts "${new_hostname}"
    log_ok "hostname: ${new_hostname}"
}

# Point 127.0.1.1 at the new hostname. Renaming the host without this leaves the
# machine unable to resolve its own name — Pi OS ships `127.0.1.1 raspberrypi`,
# so every sudo pays a resolver timeout and warns, and anything that resolves its
# own hostname (mDNS advertisement of <host>.local, local name lookups) breaks.
# Idempotent: rewrites the existing 127.0.1.1 line if there is one, else appends.
_update_etc_hosts() {
    local new_hostname="$1"
    local hosts="${ETC_HOSTS:-/etc/hosts}"

    [[ -f "${hosts}" ]] || return 0

    if grep -qE '^127\.0\.1\.1[[:space:]]' "${hosts}"; then
        sed -i -E "s/^127\.0\.1\.1[[:space:]]+.*/127.0.1.1\t${new_hostname}/" "${hosts}"
    else
        printf '127.0.1.1\t%s\n' "${new_hostname}" >> "${hosts}"
    fi
}

# =============================================================================
# Phase 18: Start services
# =============================================================================

_runtime_main_pid() {
    systemctl show -p MainPID --value anolis-runtime 2>/dev/null || true
}

# Whether the runtime running now is the one phase_start found before its
# failed restart: the same nonzero systemd main pid (review of #905). A
# restart policy can start the new binary afterwards, under a new pid.
_running_runtime_is_previous() {
    local now
    now=$(_runtime_main_pid)
    [[ -n "${PRE_RESTART_PID}" && "${PRE_RESTART_PID}" != "0" && "${now}" == "${PRE_RESTART_PID}" ]]
}

phase_start() {
    if [[ ${NO_START} -eq 1 ]]; then
        log_skip "start: --no-start specified"
        return
    fi

    PRE_RESTART_PID=$(_runtime_main_pid)
    systemctl restart anolis-runtime 2>/dev/null || {
        log_warn "start: failed to restart anolis-runtime"
        RUNTIME_RESTART_FAILED=1
        return
    }
    log_ok "start: anolis-runtime restarted"
}

# =============================================================================
# Phase 19: Health check
# =============================================================================

# Read the top-level mapping `block` of a YAML file the way the runtime's YAML
# parser (yaml-cpp) reads it, without python, so it works on an offline
# --local host that has no pyyaml (#530). The block is read in block style
# only (`key` a direct child, at any indentation); a flow mapping reads as
# nothing. The first of duplicate keys counts, as in yaml-cpp, and
# the file ends at a second `---` or at `...`, as yaml-cpp reads only its first
# document. A quoted value loses its quotes (`''` is a quote inside single
# quotes; `\"` and `\\` are resolved in double quotes, and any other escape is
# left as written), and a plain one its trailing comment.
#
#   _yaml_block_value <file> <block> <key>            the value; empty if absent
#   _yaml_block_value <file> <block> <key> present    "1" if the key is there
#
# The reader is not a YAML parser: it reads as yaml-cpp does only the subset
# _yaml_block_check describes, and a caller that must not guess checks the
# file with that first.
_yaml_block_value() {
    local cfg="$1" block="$2" key="$3" mode="${4:-value}"
    [[ -f "${cfg}" ]] || return 0
    # Bytes, not characters: the byte-order mark is three of them.
    LC_ALL=C awk -v blk="${block}" -v key="${key}" -v mode="${mode}" '
        BEGIN {
            state = 0       # 0: outside the block, 1: in it, 3: done
        }
        # A scalar: quotes removed, or a plain one up to a comment.
        function scalar(s,   q, i, c, n, out) {
            sub(/^[ \t]+/, "", s)
            q = substr(s, 1, 1)
            if (q == "\"" || q == "\047") {
                out = ""
                for (i = 2; i <= length(s); i++) {
                    c = substr(s, i, 1)
                    if (q == "\"" && c == "\\") {
                        i++; n = substr(s, i, 1)
                        out = out ((n == "\\" || n == "\"") ? n : "\\" n)
                        continue
                    }
                    if (c == q) {
                        if (q == "\047" && substr(s, i + 1, 1) == q) { out = out q; i++; continue }
                        return out
                    }
                    out = out c
                }
                return out
            }
            sub(/[ \t]+#.*$/, "", s)
            sub(/[ \t]+$/, "", s)
            return s
        }
        # The key of a "key: value" entry, unquoted; empty when it is not one.
        function entry_key(s,   k) {
            sub(/^[ \t]+/, "", s)
            if (s ~ /^"[^"]*"[ \t]*:([ \t]|$)/ || s ~ /^\047[^\047]*\047[ \t]*:([ \t]|$)/) {
                k = substr(s, 2); sub(/["\047][ \t]*:.*$/, "", k); return k
            }
            if (s !~ /^[^ \t:#][^:]*:([ \t]|$)/) return ""
            k = s; sub(/[ \t]*:([ \t].*)?$/, "", k); return k
        }
        # The raw value text of a "key: value" entry.
        function entry_raw(s) {
            sub(/^[ \t]+/, "", s)
            if (s ~ /^["\047]/) { sub(/^("[^"]*"|\047[^\047]*\047)[ \t]*:/, "", s) }
            else { sub(/^[^:]*:/, "", s) }
            sub(/^[ \t]+/, "", s)
            return s
        }
        # One entry of the block. The first of duplicate keys is kept.
        function entry(k, raw) {
            if (!(k in seen)) { seen[k] = 1; val[k] = raw }
        }
        { sub(/\r$/, "") }
        NR == 1 && substr($0, 1, 3) == "\357\273\277" { $0 = substr($0, 4) }
        done { next }
        /^(---|\.\.\.)([ \t]|$)/ { if (started) done = 1; next }
        /^[^ \t#]/ {
            started = 1
            if (state == 1) state = 3
            if (entry_key($0) != blk || ++headers > 1) next
            rest = entry_raw($0)
            if (rest == "" || rest ~ /^#/) { state = 1; indent = -1; next }
            state = 3
            next
        }
        state == 1 && /^[ \t]*(#|$)/ { next }
        state == 1 {
            match($0, /^ */)
            line = substr($0, RLENGTH + 1)
            if (indent < 0) indent = RLENGTH
            if (RLENGTH == indent && entry_key(line) != "") entry(entry_key(line), entry_raw(line))
        }
        END {
            if (key in seen) {
                if (mode == "present") print 1
                else print scalar(val[key])
            }
        }
    ' "${cfg}"
}

# Can _yaml_block_value read <file>'s http block as the runtime (yaml-cpp) reads
# it? It can for a strict subset of YAML, and this prints the first thing in
# the file outside that subset, or nothing (#530). The subset:
#
#   - at most one `---`, on the first content line, with nothing after it but
#     a comment; no `...`, no `%` directive, no byte-order mark, no CR left
#     inside a line, no NUL byte;
#   - at column 0, only a name and a colon (a name: a letter or `_`, then
#     letters, digits, `_` or `-`), at least one; or a sequence entry (`-`
#     then a blank or the end) as the value of the key just above it, when
#     that key is not http and has nothing after its colon but a comment
#     (PyYAML writes `providers:` then `- id: ...`);
#   - `http:` once, in block style: its children at one consistent
#     indentation, each a name and a colon; a sequence entry at that
#     indentation only as the value of the child just above it, when that
#     child is not one of <keys> and has nothing after its colon but a
#     comment. A flow mapping or sequence for http is refused, whatever it
#     holds, and so is a sequence as http's own value;
#   - for the keys named in <keys>: a plain value or a value quoted on one line
#     (with only the escapes \" and \\), and no anchor, alias, tag, block
#     scalar, collection, sequence entry or value continued on the next line;
#     a `port` that is a plain decimal number. A plain value is the text after
#     the colon, up to a comment, that does not start with a quote, `[`, `{`,
#     `&`, `!`, `*`, `|`, `>`, or a `-` followed by a blank or the end, and
#     holds no `:` followed by a blank or the end;
#   - anywhere in the file: no quote or bracket left open at the end of a line
#     (a tag or anchor before a value does not hide its quote, and one
#     written with a quote or a flow character `"'[]{},` is refused), no `? `
#     explicit key, no alias, no quoted mapping key, no block scalar with an
#     indentation indicator or a line less indented than its first, no tab
#     in the indentation, and no NEL, line or paragraph separator character; a
#     `#` comment on its own line, or after a value outside quotes.
#
# Block scalars (`|`, `>`) are allowed outside http's watched keys, after a
# key that is a name; of their lines only the indentation is checked, and
# they must be indented past the key (under `- key: |`, past `key`).
#
# Every "http" above is <block> when one is given, and then the line of what was
# found is printed too.
#
#   _yaml_block_check <file> "<k1 k2 ...>" [<block>]
_yaml_block_check() {
    local cfg="$1" keys="$2" block="${3:-http}"
    [[ -f "${cfg}" ]] || { printf 'a file that does not exist'; return 0; }
    LC_ALL=C awk -v keys="${keys}" -v blk="${block}" -v lines="${3:+1}" '
        BEGIN { n = split(keys, kl, " "); for (i = 1; i <= n; i++) watched[kl[i]] = 1; reason = "" }
        function bad(r, at) {
            if (at == "") at = NR
            if (reason == "") reason = r (lines && at > 0 ? " (line " at ")" : "")
        }
        function indent_of(s) { match(s, /^ */); return RLENGTH }
        # Scan a line from `from`: leave it with no quote or bracket open, or
        # say it does. A quote opens a scalar only where a value starts.
        # A tag (!...) or anchor (&...) where a value starts is a property of
        # that value: skipped to the next blank, the value still starts after
        # it. An explicit key (? ) is outside the subset: it sets `shape`.
        function open_at_end(s, from,   i, c, prev, q, depth, vs, nx) {
            q = ""; depth = 0; vs = 1; prev = " "; shape = ""
            for (i = from; i <= length(s); i++) {
                c = substr(s, i, 1)
                nx = substr(s, i + 1, 1)
                if (q == "\"") {
                    if (c == "\\") i++
                    else if (c == q) { q = ""; vs = 0; if (substr(s, i + 1) ~ /^[ \t]*:/) shape = "a quoted mapping key" }
                    prev = c; continue
                }
                if (q == "\047") {
                    if (c == q) {
                        if (nx == q) i++
                        else { q = ""; vs = 0; if (substr(s, i + 1) ~ /^[ \t]*:/) shape = "a quoted mapping key" }
                    }
                    prev = c; continue
                }
                if (c == " " || c == "\t") { prev = c; continue }
                if (c == "#" && (prev == " " || prev == "\t")) break
                if ((c == "!" || c == "&") && vs) {
                    while (i < length(s) && substr(s, i + 1, 1) !~ /[ \t]/) {
                        i++
                        if (substr(s, i, 1) ~ /["\047[\]{},]/) shape = "a tag or anchor written with a quote or flow character"
                    }
                    prev = substr(s, i, 1); continue
                }
                if (c == "?" && vs && (nx == "" || nx ~ /[ \t]/)) { shape = "an explicit key (?)"; vs = 1; prev = c; continue }
                if (c == "*" && vs) { shape = "an alias (*)"; vs = 0; prev = c; continue }
                if ((c == "\"" || c == "\047") && vs) q = c
                else if ((c == "[" || c == "{") && (vs || depth > 0)) { depth++; vs = 1 }
                else if ((c == "]" || c == "}") && depth > 0) { depth--; vs = 0 }
                else if (c == "," && depth > 0) vs = 1
                else if (c == ":" && (i == length(s) || substr(s, i + 1, 1) ~ /[ \t]/)) vs = 1
                else if (c == "-" && vs && (i == length(s) || substr(s, i + 1, 1) ~ /[ \t]/)) vs = 1
                else vs = 0
                prev = c
            }
            return (q != "" || depth != 0)
        }
        # A value quoted on one line, closed, with only a comment after it.
        function closed_alone(t,   q, i, c) {
            q = substr(t, 1, 1)
            for (i = 2; i <= length(t); i++) {
                c = substr(t, i, 1)
                if (q == "\"" && c == "\\") { i++; continue }
                if (c == q) {
                    if (q == "\047" && substr(t, i + 1, 1) == q) { i++; continue }
                    return substr(t, i + 1) ~ /^[ \t]*(#.*)?$/
                }
            }
            return 0
        }
        function plain_of(t) { sub(/[ \t]+#.*$/, "", t); sub(/[ \t]+$/, "", t); return t }
        # A block scalar starts here only after a plain-name key: a quoted key
        # whose text holds ": |" is not a header.
        function bs_header(l) { return l ~ /^(- )?[A-Za-z_][A-Za-z0-9_-]*:[ \t]*[|>]/ }
        # Start passing over a block scalar whose header sits at indentation
        # `at`. Its lines must all be indented past its key (two columns right
        # of the dash, under `- key: |`), and at least as far as its first.
        function start_bs(l, at) {
            if (l ~ /:[ \t]*[|>][-+]?[0-9]/) bad("a block scalar with an indentation indicator")
            if (l ~ /^- /) at += 2
            in_bs = 1; bs_ind = at; bs_cind = -1
        }
        # A watched key: what its value must be.
        function watched_value(k, t,   e) {
            if (t ~ /^[&!*]/) { bad("an anchor, alias or tag on " blk "." k); return }
            if (t ~ /^[|>]/) { bad("a block scalar for " blk "." k); return }
            if (t ~ /^[[{]/ || t ~ /^-([ \t]|$)/) { bad(blk "." k " written as other than a scalar"); return }
            if (t ~ /^["\047]/) {
                if (!closed_alone(t)) { bad(blk "." k " not quoted on one line, alone"); return }
                if (t ~ /^"/) { e = t; gsub(/\\\\/, "", e); gsub(/\\"/, "", e); if (e ~ /\\/) bad("an escape sequence in " blk "." k) }
                return
            }
            if (plain_of(t) ~ /:([ \t]|$)/) bad(blk "." k " written as other than a plain scalar")
            if (k == "port" && plain_of(t) !~ /^([1-9][0-9]*|0)$/) bad(blk "." k " written as other than a plain decimal number")
        }
        {
            sub(/\r$/, "")
            if (index($0, "\r")) bad("a carriage return inside a line (CR line endings)")
            if (index($0, "\000")) bad("a NUL byte")
            # NEL, LS and PS in UTF-8: yaml-cpp breaks no line on them, and refuses the file.
            if (index($0, "\302\205") || index($0, "\342\200\250") || index($0, "\342\200\251"))
                bad("a NEL, line separator or paragraph separator character")
        }
        NR == 1 && substr($0, 1, 3) == "\357\273\277" { bad("a byte-order mark"); $0 = substr($0, 4) }
        # The lines of a block scalar are its text.
        in_bs {
            if ($0 ~ /^ *$/) next
            if (indent_of($0) > bs_ind) {
                if (bs_cind < 0) bs_cind = indent_of($0)
                else if (indent_of($0) < bs_cind) bad("a block scalar line less indented than its first")
                next
            }
            in_bs = 0
        }
        /^[ \t]*(#|$)/ { next }
        /^ *\t/ { bad("a tab in the indentation"); next }
        /^---([ \t]|$)/ {
            if (started || dashes++) bad("a second document marker")
            else if ($0 !~ /^---[ \t]*(#.*)?$/) bad("content on the --- line")
            next
        }
        /^\.\.\.([ \t]|$)/ { bad("a document end marker"); next }
        /^%/ { bad("a directive"); next }
        {
            ind = indent_of($0)
            line = substr($0, ind + 1)
            if (ind > 0 && !started) { bad("an indented first line"); next }
            # (A flow http is refused below, by name, whatever its lines hold.)
            if (!(ind == 0 && line ~ ("^" blk ":[ \t]*[[{]"))) {
                if (open_at_end(line, 1)) bad("a quoted value or a collection over several lines")
                # An alias is refused at the end, so that one on http or on a
                # key it reads is named for that key.
                if (shape == "an alias (*)") { if (alias == "") alias_at = NR; alias = shape }
                else if (shape != "") bad(shape)
            }
            rest = line; sub(/^[^:]*:[ \t]*/, "", rest)
        }
        ind == 0 && line ~ /^-([ \t]|$)/ {
            started = 1
            if (state == 1) { bad("a sequence under " blk); state = 3; next }
            if (!seq_ok) { bad("a top-level line not written name: value"); next }
            seq_on = 1
            if (bs_header(line)) start_bs(line, 0)
            next
        }
        ind == 0 {
            started = 1
            if (state == 1) { if (!children) bad("an empty " blk); state = 3 }
            if (line !~ /^[A-Za-z_][A-Za-z0-9_-]*:([ \t]|$)/) { bad("a top-level line not written name: value"); next }
            k = line; sub(/:.*$/, "", k)
            # With nothing after its colon, its value may be a sequence written
            # at column 0 (http refuses that above, as state 1).
            seq_ok = (rest == "" || rest ~ /^#/); seq_on = 0
            if (bs_header(line)) start_bs(line, 0)
            if (k != blk) next
            if (++headers > 1) { bad("a second top-level " blk); next }
            if (rest ~ /^[[{]/) { bad(blk " in flow style (write " blk ": in block style)"); state = 3; next }
            if (rest == "" || rest ~ /^#/) { state = 1; cind = -1; children = 0; next }
            if (rest ~ /^[&!*]/) bad("an anchor, alias or tag on " blk)
            else bad(blk " written as other than a mapping")
            state = 3
            next
        }
        state == 1 {
            if (cind < 0) cind = ind
            if (ind == cind && line ~ /^-([ \t]|$)/) {
                if (last in watched) bad("a value of " blk "." last " on the next line")
                else if (!hseq_ok) bad("a line in " blk " not written name: value")
                hseq_on = 1
                if (bs_header(line)) start_bs(line, ind)
            } else if (ind == cind) {
                children++
                if (line !~ /^[A-Za-z_][A-Za-z0-9_-]*:([ \t]|$)/) { bad("a line in " blk " not written name: value"); last = ""; next }
                k = line; sub(/:.*$/, "", k)
                if (k in watched) watched_value(k, rest)
                else if (bs_header(line)) start_bs(line, ind)
                last = k
                hseq_ok = (rest == "" || rest ~ /^#/); hseq_on = 0
            } else if (ind > cind) {
                if (last in watched) bad("a value of " blk "." last " on the next line")
                if (!hseq_on) hseq_ok = 0
                if (bs_header(line)) start_bs(line, ind)
            } else {
                bad("an indentation in " blk " the reader does not follow")
            }
            next
        }
        # A line of another top-level block: only its block scalars matter here,
        # and whether its key still takes a sequence at column 0.
        { if (!seq_on) seq_ok = 0; if (bs_header(line)) start_bs(line, ind) }
        END {
            if (!started) bad("a file with no top-level key", 0)
            if (state == 1 && !children) bad("an empty " blk, 0)
            if (alias != "") bad(alias, alias_at)
            if (reason != "") print reason
        }
    ' "${cfg}"
}

# A YAML boolean as the runtime's as<bool>() reads it (yaml-cpp: y, yes, true,
# on and their negatives, all lower case, all upper case, or capitalised; a
# quoted one counts). Prints true or false, or nothing for any other value.
_yaml_bool() {
    case "$1" in
        y | Y | yes | Yes | YES | true | True | TRUE | on | On | ON) printf 'true' ;;
        n | N | no | No | NO | false | False | FALSE | off | Off | OFF) printf 'false' ;;
    esac
}

# Read a scalar key from the top-level `http:` block of a runtime config.
_http_value() {
    _yaml_block_value "$1" http "$2"
}

# Resolve a runtime_profiles map key to its (project-relative) config path.
# Prints the empty string when the map or key is absent.
_profile_variant_path() {
    local mp="$1" key="$2"
    [[ -f "${mp}" ]] || return 0
    awk -v key="${key}:" '
        /^[[:alpha:]]/ { in_blk = ($1 == "runtime_profiles:") }
        in_blk && $1 == key { gsub(/["\x27]/, "", $2); print $2; exit }
    ' "${mp}"
}

# Print the space-separated runtime_profiles keys (empty if the map is absent).
_profile_variant_keys() {
    local mp="$1"
    [[ -f "${mp}" ]] || return 0
    awk '
        { sub(/\r$/, "") }
        /^[[:alpha:]]/ { in_blk = ($1 == "runtime_profiles:") }
        in_blk && /^  [A-Za-z0-9_-]+:/ { k = $1; sub(/:$/, "", k); printf "%s ", k }
    ' "${mp}"
}

# Print a reason string if a runtime config is NOT inert, else print nothing.
# Default-deny: inert requires automation.enabled to be positively false/absent
# AND no mode_transition_hooks declared. The runtime parses enabled with
# yaml-cpp (accepts true/yes/on/y in any case, quoted or not — core/runtime/
# config.cpp), so anything not explicitly false-ish is treated as enabled here.
# A flow-style `automation:` block cannot be verified offline and is refused.
# Hooks are refused as conservative policy: a variant that declares them is one
# flag-flip from actuation, so it is not a clean inert baseline (the canonical
# manual/telemetry variants declare none). Tolerates CRLF and trailing comments.
_automation_inert_violation() {
    local cfg="$1"
    [[ -f "${cfg}" ]] || return 0
    awk '
        { sub(/\r$/, "") }
        /^automation:/ {
            in_blk = 1
            rest = $0
            sub(/^automation:[[:space:]]*/, "", rest)
            sub(/[[:space:]]*#.*/, "", rest)
            if (rest != "") { print "automation is not a plain block mapping (" rest ")"; exit }
            next
        }
        /^[[:alpha:]]/ { in_blk = 0 }
        in_blk && $1 == "enabled:" {
            v = $2
            gsub(/["\047]/, "", v)
            lv = tolower(v)
            if (lv != "" && lv != "false" && lv != "no" && lv != "off" && lv != "n") {
                print "automation.enabled=" v
                exit
            }
        }
        in_blk && $1 == "mode_transition_hooks:" {
            print "mode_transition_hooks present"
            exit
        }
    ' "${cfg}"
}

# Verify a runtime config is inert (safe to boot without an operator). install.sh
# only ever activates an inert variant; automation is activated later from
# Operate. `mode` is `die` (refuse a fresh install of a non-inert config) or
# `warn` (an operator-activated config preserved across an upgrade must not brick
# the machine).
verify_inert_runtime_config() {
    local cfg="$1" mode="${2:-die}"
    local violation
    violation=$(_automation_inert_violation "${cfg}")
    [[ -z "${violation}" ]] && return 0

    if [[ "${mode}" == "warn" ]]; then
        log_warn "config (runtime): active config is not inert (${violation}); preserved as-is"
        return 0
    fi

    log_err "config (runtime): selected variant is not inert (${violation})"
    log_info "install.sh boots inert; activate automation from Operate after install."
    die "refusing to install a non-inert runtime config"
}

# Read the runtime HTTP port from the installed runtime config, falling back to
# DEFAULT_PORT.
_runtime_port() {
    local port
    port=$(_http_value "${PREFIX}/config/runtime.yaml" port)
    if [[ "${port}" =~ ^[0-9]+$ ]]; then
        printf '%s' "${port}"
    else
        printf '%s' "${DEFAULT_PORT}"
    fi
}

# True when this host has IPv6 up, so a socket can be bound on ::1.
_ipv6_available() {
    [[ -s /proc/net/if_inet6 ]]
}

# The address to reach the runtime on, for the health probes, as a URL host.
# The probes carry the API token, so they go to the address the runtime itself
# listens on: nobody else can bind it while the runtime holds it. Never
# `localhost`, which resolves to ::1 first on Debian: a runtime bound to IPv4
# leaves [::1]:<port> free for any local user to listen on and collect the
# token (#534). A wildcard bind is reached on loopback; a name the runtime
# resolves itself (`localhost`) is reached where it binds first, ::1 when IPv6
# is up.
_runtime_probe_host() {
    local bind
    bind=$(_http_value "${PREFIX}/config/runtime.yaml" bind)
    case "${bind}" in
        "" | 0.0.0.0) printf '127.0.0.1' ;;
        :: | ::1) printf '[::1]' ;;
        localhost)
            if _ipv6_available; then printf '[::1]'; else printf '127.0.0.1'; fi
            ;;
        *:*) printf '[%s]' "${bind}" ;;
        *) printf '%s' "${bind}" ;;
    esac
}

# Whether the runtime in ${PREFIX}/bin reads a null http.auth_token as unset.
# Releases up to 0.11.0 read it as the string "null", and this script can act
# on one (an older pin or bundle, --rollback, --allow-downgrade). A version
# that cannot be read counts as older.
_runtime_reads_null_token_as_unset() {
    local v
    v=$(_runtime_binary_version "${PREFIX}/bin/anolis-runtime")
    [[ -n "${v}" && "${v}" != "0.11.0" ]] \
        && [[ "$(printf '%s\n0.11.0\n' "${v}" | sort -V | head -n1)" == "0.11.0" ]]
}

# What the installed runtime.yaml's http.auth_token holds: "token", "null" (no
# value, `~`, `null`, `Null`, `NULL`, `!!null`), or nothing for a quoted empty
# string or no key. A key with no value on its line takes a more indented next
# line as its value. Reads the block style install.sh renders; a flow-style
# http block is not seen here (the bundle step checks every form before a
# config is shipped).
_config_api_token_kind() {
    local cfg="${PREFIX}/config/runtime.yaml"
    [[ -f "${cfg}" ]] || return 0
    awk '
        # "blank", "none" (a quoted empty string), "null" or "token".
        function kind_of(v) {
            sub(/^[[:space:]]+/, "", v)
            sub(/(^|[[:space:]]+)#.*$/, "", v)
            sub(/[[:space:]]+$/, "", v)
            if (v == "") return "blank"
            if (v ~ /^(""|\047\047)$/) return "none"
            if (v ~ /^(~|null|Null|NULL)$/ || v ~ /^!!null([[:space:]]|$)/) return "null"
            return "token"
        }
        { sub(/\r$/, "") }
        pending {
            if ($0 ~ /^[[:space:]]*(#|$)/) next
            match($0, /^ */)
            if (RLENGTH > key_indent) kind = kind_of($0)
            exit
        }
        /^[^[:space:]#]/ { in_blk = ($1 == "http:") }
        in_blk && $1 == "auth_token:" {
            v = $0
            sub(/^[^:]*:/, "", v)
            kind = kind_of(v)
            if (kind == "blank") {
                kind = "null"
                match($0, /^ */)
                key_indent = RLENGTH
                pending = 1
                next
            }
            exit
        }
        END { if (kind == "token" || kind == "null") print kind }
    ' "${cfg}"
}

# True when the runtime in ${PREFIX}/bin takes its token from runtime.yaml.
_config_sets_api_token() {
    case "$(_config_api_token_kind)" in
        token) return 0 ;;
        null) ! _runtime_reads_null_token_as_unset ;;
        *) return 1 ;;
    esac
}

# The http.auth_token the runtime in ${PREFIX}/bin uses from runtime.yaml, quotes
# removed (the reader removes them: what is left is the token). Prints nothing
# when it uses none.
_config_api_token() {
    if [[ "$(_config_api_token_kind)" == null ]]; then
        _runtime_reads_null_token_as_unset || printf 'null'
        return 0
    fi
    _http_value "${PREFIX}/config/runtime.yaml" auth_token
}

# The runtime's API token, resolved as the runtime resolves it: http.auth_token
# in runtime.yaml, else ANOLIS_API_TOKEN from runtime.env. Prints nothing when
# neither is set (auth off, or a config this install did not provision).
# runtime.env is read as systemd's EnvironmentFile= reads it: the last
# assignment wins, a trailing CR is dropped and surrounding double quotes are
# removed.
_runtime_api_token() {
    local token
    token=$(_config_api_token)
    if [[ -z "${token}" && -r "${RUNTIME_ENV_FILE}" ]]; then
        # shellcheck disable=SC2016  # sed's $ (last line), not a shell expansion
        token=$(sed -n '/^ANOLIS_API_TOKEN=/{s///;h;}; ${x;p;}' "${RUNTIME_ENV_FILE}")
        token="${token%$'\r'}"
        if [[ "${token}" == \"*\" ]]; then
            token="${token:1:${#token}-2}"
        fi
    fi
    printf '%s' "${token}"
}

# curl against the runtime's own API. With auth on, loopback requests need the
# token too, so send it when there is one. The header goes to curl on stdin
# (-H @-), never in its argv, where `ps` would show it. The URL stays last.
_runtime_curl() {
    local token
    token=$(_runtime_api_token)
    local bounds=(--connect-timeout "${RUNTIME_CURL_CONNECT_TIMEOUT}" --max-time "${RUNTIME_CURL_MAX_TIME}")
    if [[ -z "${token}" ]]; then
        curl "${bounds[@]}" "$@"
        return
    fi
    curl "${bounds[@]}" -H @- "$@" <<< "Authorization: Bearer ${token}"
}

# The run registry fails soft: if its data dir cannot be created the runtime
# logs one WARN at boot and GET /v0/runs answers 503 for the life of the
# process, while /v0/runtime/status stays green. An install that only checks
# status reports success over a registry that is not recording (#302). Pure:
# exit status is the answer: 1 when it answers anything but 200, 2 when it does
# not answer (#1244).
_run_registry_available() {
    local base_url="$1"
    local code
    code=$(_runtime_curl -sS -o /dev/null -w '%{http_code}' "${base_url}/v0/runs" 2>/dev/null) || return 2
    [[ "${code}" == "200" ]]
}

# Print "<provider_id> <lifecycle_state>" for each provider in
# GET /v0/providers/health. Return 1 when the endpoint does not answer, and 2
# when it answers with a body that is empty, is not JSON, or has no providers
# list. Each provider entry is read by key: a device's provider-declared
# descriptor_tags can hold any key, provider_id too (#363). An entry with no
# provider_id, or an empty one (#388), is skipped; one with no lifecycle_state
# is reported as UNKNOWN. jq and python3 agree on all of this; the caller
# checks that one of them is present.
_provider_states() {
    local base_url="$1" body
    body=$(_runtime_curl -fsS "${base_url}/v0/providers/health" 2>/dev/null) || return 1
    [[ -n "${body//[[:space:]]/}" ]] || return 2
    if command -v jq >/dev/null 2>&1; then
        jq -r '.providers | if type == "array" then .[] else error end
            | select(type == "object") | select((.provider_id // "") != "")
            | "\(.provider_id) \(.lifecycle_state // "UNKNOWN")"' <<< "${body}" 2>/dev/null || return 2
    else
        python3 -c 'import json, sys
providers = json.load(sys.stdin)["providers"]
if not isinstance(providers, list):
    sys.exit(1)
for p in providers:
    if isinstance(p, dict) and p.get("provider_id"):
        state = p.get("lifecycle_state")
        print(p["provider_id"], "UNKNOWN" if state is None else state)' <<< "${body}" 2>/dev/null || return 2
    fi
}

# Poll until every provider is available (RUNNING or RECOVERING) or the health
# timeout elapses, then report how many are running (#344). A shortfall is a
# warning, like the run-registry check: it does not set HEALTH_FAILED. This
# counts providers, not devices, which would need provider-specific knowledge.
_check_provider_liveness() {
    local base_url="$1" elapsed=0 out states="" answered=0 unreadable=0 total=0 running=0
    # python3 is optional for an offline --local install. Without a parser,
    # polling would only end in "did not answer" after the full timeout; say
    # why instead, at once.
    if ! command -v jq >/dev/null 2>&1 && ! command -v python3 >/dev/null 2>&1; then
        log_warn "health: providers not checked (no JSON parser: install jq or python3)"
        return
    fi
    while true; do
        if out=$(_provider_states "${base_url}"); then
            answered=1
            states="${out}"
            total=$(grep -c . <<< "${states}" || true)
            running=$(awk '$2 == "RUNNING" || $2 == "RECOVERING" { n++ } END { print n + 0 }' <<< "${states}")
            [[ ${running} -eq ${total} ]] && break
        else
            # 2: the runtime answered, but the body could not be read.
            [[ $? -eq 2 ]] && unreadable=1 || unreadable=0
        fi
        [[ ${elapsed} -ge ${HEALTH_TIMEOUT} ]] && break
        sleep ${HEALTH_INTERVAL}
        elapsed=$((elapsed + HEALTH_INTERVAL))
    done

    if [[ ${answered} -eq 0 && ${unreadable} -eq 1 ]]; then
        log_warn "health: providers unknown (GET /v0/providers/health answered, but the body was unreadable)"
        return
    fi
    if [[ ${answered} -eq 0 ]]; then
        log_warn "health: providers unknown (GET /v0/providers/health did not answer)"
        return
    fi
    if [[ ${running} -eq ${total} ]]; then
        log_ok "health: providers: ${running} of ${total} running"
        return
    fi
    log_warn "health: providers: ${running} of ${total} running"
    local id state
    while read -r id state; do
        [[ "${state}" == "RUNNING" || "${state}" == "RECOVERING" ]] && continue
        log_warn "health: provider ${id}: ${state}"
    done <<< "${states}"
    log_info "  sudo journalctl -u anolis-runtime --no-pager -n 50"
}

# Print the startup_safe_state of a GET /v0/runtime/status body as lines the
# report below formats: "achieved <rung>", "notrun <on_startup>", or "failed"
# followed by one "<tag>|<device> <function>: <reason>" line per failed or
# skipped call. The tag is "config" for a failed call the runtime marks as one
# the config cannot plan on these devices (#616), "run" for another failed
# call, and "skip" for a skipped one; any "config" call makes the first line
# "unplannable" instead of "failed". A runtime before 0.2.0 marks no call.
# Nothing when the body has no startup_safe_state (a runtime before 0.1.45).
# jq and python3 agree on all of this.
_startup_safe_state_lines() {
    local body="$1"
    if command -v jq >/dev/null 2>&1; then
        jq -r '.startup_safe_state // empty | select(type == "object")
            | if .ran != true then "notrun \(.on_startup // "")"
              elif .safe_state_achieved == true then "achieved \(.software_safe_state // "unknown")"
              else (if any(.failed_actions // [] | .[]; type == "object" and .cause == "config")
                    then "unplannable" else "failed" end),
                (.failed_actions // [] | .[] | select(type == "object")
                    | "\(if .cause == "config" then "config" else "run" end)|\(.device_handle // "?") \(.function // "?"): \(.error // "failed")"),
                (.skipped_actions // [] | .[] | select(type == "object")
                    | "skip|\(.device_handle // "?") \(.function // "?"): skipped, \(.reason // "absent")")
              end' <<< "${body}" 2>/dev/null
    elif command -v python3 >/dev/null 2>&1; then
        python3 -c 'import json, sys
s = json.load(sys.stdin).get("startup_safe_state")
if not isinstance(s, dict):
    sys.exit(0)
if s.get("ran") is not True:
    print("notrun", s.get("on_startup") or "")
elif s.get("safe_state_achieved") is True:
    print("achieved", s.get("software_safe_state") or "unknown")
else:
    failed = [a for a in s.get("failed_actions") or [] if isinstance(a, dict)]
    print("unplannable" if any(a.get("cause") == "config" for a in failed) else "failed")
    for a in failed:
        tag = "config" if a.get("cause") == "config" else "run"
        print("%s|%s %s: %s" % (tag, a.get("device_handle", "?"), a.get("function", "?"), a.get("error", "failed")))
    for a in s.get("skipped_actions") or []:
        if isinstance(a, dict):
            print("skip|%s %s: skipped, %s" % (a.get("device_handle", "?"), a.get("function", "?"), a.get("reason", "absent")))' <<< "${body}" 2>/dev/null
    fi
}

# Every install restarts the runtime, and the restart runs safety.on_startup
# again, so report what it did (#471). A safe state not achieved is a
# warning, not a failed install: a board that comes up tripped after downtime
# is an expected state the operator clears. One the config cannot plan on
# these devices is not: it fails the same way on every restart and every
# e-stop, so the install fails (#616).
# A failed request or an unreadable body is asked for again (#1244): five
# tries 2 s apart, each bounded by RUNTIME_CURL_MAX_TIME, 33 s in all. With no
# answer that can be read, or no JSON parser to read one, it warns.
_report_startup_safe_state() {
    local url="$1" body lines first i why rc
    if ! command -v jq >/dev/null 2>&1 && ! command -v python3 >/dev/null 2>&1; then
        why="no JSON parser: install jq or python3"
    else
        for i in 1 2 3 4 5; do
            rc=0
            body=$(_runtime_curl -fsS "${url}" 2>/dev/null) || rc=$?
            if [[ ${rc} -eq 22 ]]; then
                why="GET /v0/runtime/status answered with an error"
            elif [[ ${rc} -ne 0 ]]; then
                why="GET /v0/runtime/status did not answer"
            elif [[ "${body}" =~ ^[[:space:]]*\{ ]] && lines=$(_startup_safe_state_lines "${body}"); then
                why=""
                break
            else
                why="GET /v0/runtime/status answered, but the body was unreadable"
            fi
            [[ ${i} -eq 5 ]] || sleep 2
        done
    fi
    if [[ -n "${why}" ]]; then
        log_warn "health: startup safe state not checked (${why})"
        log_info "  The outputs may not be in their safe state. Read startup_safe_state in the answer to:"
        if _config_sets_api_token; then
            log_info "  GET ${url}, with the http.auth_token in ${PREFIX}/config/runtime.yaml as 'Authorization: Bearer <token>'"
        else
            log_info "  sudo sed -n 's/^ANOLIS_API_TOKEN=/Authorization: Bearer /p' ${RUNTIME_ENV_FILE} | curl -sS -H @- ${url}"
        fi
        return 0
    fi
    [[ -n "${lines}" ]] || return 0
    first=$(head -n 1 <<< "${lines}")
    case "${first}" in
        "achieved "*)
            log_ok "health: startup safe state achieved (${first#achieved })"
            ;;
        "notrun leave")
            log_skip "health: startup safe state not run (on_startup: leave)"
            ;;
        "notrun "*)
            log_skip "health: startup safe state not run (no software safe state declared)"
            ;;
        failed | unplannable)
            if [[ "${first}" == unplannable ]]; then
                local refused
                refused=$(grep -m 1 '^config|' <<< "${lines}")
                SAFE_STATE_REFUSED="${refused#config|}"
                SAFE_STATE_UNPLANNABLE=1
                log_err "health: safety.safe_state cannot run on this machine's devices: ${SAFE_STATE_REFUSED}"
                log_info "  The runtime refuses it before it reaches the devices, on every restart and every e-stop."
            else
                log_warn "health: startup safe state NOT achieved"
            fi
            local line
            while IFS= read -r line; do
                log_info "  ${line#*|}"
            done < <(tail -n +2 <<< "${lines}")
            ;;
    esac
}

# A crash-looping runtime is a failed install, not a warning (#172), and so
# is a safe state the config cannot plan on these devices (#616).
_install_failed() {
    # A failed restart fails the install even when something answers on the
    # port: that is not the runtime just installed (#744).
    [[ ${HEALTH_FAILED} -eq 1 || ${RUNTIME_RESTART_FAILED} -eq 1 || ${SAFE_STATE_UNPLANNABLE} -eq 1 ]]
}

# After a restart, for a runtime that cannot be asked over HTTP: fail when its
# process does not last RUNTIME_WATCH_TIME seconds (#1254). The unit's main pid
# is enough for that. It is 0 while the runtime is down, and another one once
# systemd has started it again. Whether it is ready the pid does not say, so a
# slow start passes. NRestarts can still count crashes from before the restart.
_watch_runtime_process() {
    local pid now
    pid=$(_runtime_main_pid)
    [[ "${pid}" =~ ^[0-9]+$ ]] || return 0
    now="${pid}"
    if [[ "${pid}" != 0 ]]; then
        sleep "${RUNTIME_WATCH_TIME}"
        now=$(_runtime_main_pid)
        [[ "${now}" =~ ^[0-9]+$ ]] || return 0
    fi
    if [[ "${pid}" != 0 && "${now}" == "${pid}" ]]; then
        log_info "health: the runtime still runs ${RUNTIME_WATCH_TIME} s after its restart (pid ${pid}); whether it is ready is not known"
        return 0
    fi
    HEALTH_FAILED=1
    HEALTH_FAILED_WHY="the runtime stopped within ${RUNTIME_WATCH_TIME} s of its restart"
    log_warn "health: ${HEALTH_FAILED_WHY}"
    log_info "  sudo journalctl -u anolis-runtime --no-pager -n 20"
}

phase_health() {
    if [[ ${NO_START} -eq 1 ]]; then
        log_skip "health: skipped (services not started)"
        return
    fi

    # The offline --local route does not need curl on the target, and every
    # check below is a curl call. Without it each poll fails as if the runtime
    # were down: the install would wait out the timeout and fail a runtime
    # that is up (#536). Say what was not checked, at once. The restart's exit
    # status is a weak signal: the unit is Type=simple, so a restart fails on a
    # start job systemd cannot run (no such unit, for one), never on a runtime
    # that crashes after it starts. For that one its process is watched.
    # With http.enabled: false nothing answers either (#1250).
    local hint="Install curl (sudo apt install curl) for these checks to run."
    if [[ "$(_yaml_bool "$(_http_value "${PREFIX}/config/runtime.yaml" enabled)")" == false ]]; then
        HEALTH_NOT_CHECKED_WHY="the API is off"
        hint="http.enabled is false in ${PREFIX}/config/runtime.yaml. Look yourself: sudo systemctl status anolis-runtime"
    elif ! command -v curl >/dev/null 2>&1; then
        HEALTH_NOT_CHECKED_WHY="curl not found"
    fi
    if [[ -n "${HEALTH_NOT_CHECKED_WHY}" ]]; then
        log_warn "health: not checked: ${HEALTH_NOT_CHECKED_WHY}"
        log_info "  Not verified: runtime status, run registry, startup safe state and provider liveness."
        log_info "  ${hint}"
        HEALTH_NOT_CHECKED=1
        if [[ ${RUNTIME_RESTART_FAILED} -eq 0 ]]; then
            _watch_runtime_process
        else
            HEALTH_FAILED=1
        fi
        return
    fi

    local base
    base="http://$(_runtime_probe_host):$(_runtime_port)"
    local url="${base}/v0/runtime/status"
    local elapsed=0

    while [[ ${elapsed} -lt ${HEALTH_TIMEOUT} ]]; do
        local poll_start=${SECONDS}
        if _runtime_curl -fsS "${url}" &>/dev/null; then
            local version
            version=$(_runtime_curl -fsS "${url}" 2>/dev/null | grep -o '"version":"[^"]*"' | head -1 | sed 's/"version":"\(.*\)"/\1/' || echo "unknown")
            # The restart failed, so whatever answers is not known to run this
            # install's binaries: the runtime from before it, kept running, or
            # one a restart policy started since. It is named only when its
            # systemd main pid shows which, and not checked either way
            # (review of #859, #905, #917).
            if [[ ${RUNTIME_RESTART_FAILED} -eq 1 ]]; then
                if _running_runtime_is_previous; then
                    log_warn "health: a runtime answers (v${version}), but the restart failed: it is the one from before this install (pid ${PRE_RESTART_PID})"
                elif [[ -z "${PRE_RESTART_PID}" || "${PRE_RESTART_PID}" == "0" ]]; then
                    log_warn "health: a runtime answers (v${version}), but the restart failed, and none was running before it; which binaries it runs is unknown, so it is not checked"
                else
                    log_warn "health: a runtime answers (v${version}), but the restart failed, and it started after that restart; which binaries it runs is unknown, so it is not checked"
                fi
                return
            fi
            log_ok "health: runtime responding (v${version})"
            local registry=0
            _run_registry_available "${base}" || registry=$?
            if [[ ${registry} -eq 0 ]]; then
                log_ok "health: run registry available"
            elif [[ ${registry} -eq 2 ]]; then
                log_warn "health: run registry not checked (GET /v0/runs did not answer)"
            else
                log_warn "health: run registry NOT available (GET /v0/runs did not answer 200) -- runs are not being recorded"
                log_info "  sudo journalctl -u anolis-runtime --no-pager | grep 'Run registry'"
            fi
            _report_startup_safe_state "${url}"
            _check_provider_liveness "${base}"
            return
        fi
        # A poll that hung until curl gave up spent its own time too (#745).
        local poll_took=$((SECONDS - poll_start))
        sleep ${HEALTH_INTERVAL}
        elapsed=$((elapsed + HEALTH_INTERVAL + poll_took))
    done

    log_warn "health: runtime not responding after ${HEALTH_TIMEOUT}s"
    # A runtime that never came up is a failed install. Do not exit 0 here:
    # `curl | sudo bash` and workbench's deploy.py both read the exit code, and
    # a green exit on a crash-looping service hides the breakage (#172).
    HEALTH_FAILED=1
    log_info "Check logs:"
    log_info "  sudo systemctl status anolis-runtime"
    log_info "  sudo journalctl -u anolis-runtime --no-pager -n 20"
}

# =============================================================================
# Phase 20: Summary
# =============================================================================

phase_summary() {
    echo ""
    echo "━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━"
    # An install that is going to exit 1 is not complete (#616); why it
    # failed is printed last, below the summary.
    if _install_failed; then
        echo " Anolis installed, but NOT ready — see the end of this summary"
    elif [[ ${HEALTH_NOT_CHECKED} -eq 1 ]]; then
        echo " Anolis installed — health NOT checked (${HEALTH_NOT_CHECKED_WHY})"
    else
        echo " Anolis installation complete"
    fi
    echo "━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━"
    local port
    port=$(_runtime_port)
    log_info "Prefix:   ${PREFIX}"
    log_info "Profile:  ${INSTALLED_PROFILE:-unknown}"
    log_info "Port:     ${port}"
    local cfg="${PREFIX}/config/runtime.yaml" bind="127.0.0.1"
    if [[ -n "$(_yaml_block_value "${cfg}" http bind present)" ]]; then
        bind=$(_http_value "${cfg}" bind)
    fi
    local on_network=0
    if [[ "$(_yaml_bool "$(_http_value "${cfg}" enabled)")" == false ]]; then
        log_info "API:      off (http.enabled is false)"
    elif _is_loopback_bind "${bind}"; then
        log_info "API:      this machine only (http.bind '${bind}')"
    else
        on_network=1
        if [[ "$(_yaml_bool "$(_http_value "${cfg}" auth_enabled)")" == true ]]; then
            log_info "API:      reachable from the network, with the API token (http.bind '${bind}')"
        else
            log_warn "API:      reachable from the network WITHOUT a token (http.bind '${bind}', http.auth_enabled is not true)"
        fi
        if grep -qE "^[\"']?network[\"']?[[:space:]]*:[[:space:]]*[\"']?loopback" "${PREFIX}/projects/${INSTALLED_PROFILE:-unknown}/machine-profile.yaml" 2>/dev/null; then
            log_warn "  The project sets network: loopback, but ${cfg} opens the API."
            log_info "  It was kept from an earlier install, or its bundle was made by an install.sh older than 0.19.0."
            log_info "  Install a bundle made by 0.19.0 or later with --replace-config and the --variant this machine"
            log_info "  runs (without one, manual is installed), or set http.bind to 127.0.0.1 there and restart anolis-runtime."
        fi
    fi
    if [[ ${NO_START} -eq 1 ]]; then
        log_info "          A runtime that is already running keeps its earlier settings until it is restarted."
    fi
    if [[ ${WITH_TELEMETRY_EXPORT} -eq 1 ]]; then
        log_info "Telemetry: anolis-telemetry-export (secrets: ${TELEMETRY_ENV_FILE})"
    fi
    if [[ ${WITH_OBSERVABILITY} -eq 1 ]]; then
        # Paths only, never secrets — installs are routinely piped through tee.
        local grafana_host="localhost"
        local pw_note="admin password: ${OBSERVABILITY_ENV_FILE}"
        if [[ ${_OBS_GRAFANA_PW_UNKNOWN} -eq 1 ]]; then
            pw_note="admin password: unknown, its reset failed; see the warnings above"
        fi
        if [[ "${ARCH}" != "x86_64" ]]; then
            grafana_host="$(hostname 2>/dev/null || echo localhost).local"
        fi
        if [[ ${_OBS_GRAFANA_BIND_APPLIED} -eq 0 ]]; then
            log_info "Grafana bind unchanged: the observability step did not finish (see the warnings above)"
        elif [[ ${GRAFANA_NETWORK} -eq 1 ]]; then
            log_info "Grafana:   http://${grafana_host}:3000 (${pw_note})"
        else
            if [[ ${_OBS_GRAFANA_WAS_NETWORK} -eq 1 ]]; then
                log_info "Grafana:   now bound to 127.0.0.1 — no longer on the network (re-run with --with-grafana-network to open it)"
            fi
            log_info "Grafana:   127.0.0.1:3000 on this machine (${pw_note})"
            local tunnel_host="${grafana_host}"
            [[ "${tunnel_host}" == "localhost" ]] && tunnel_host="<host>"
            log_info "  from another machine: ssh -L 3000:127.0.0.1:3000 ${SUDO_USER:-<user>}@${tunnel_host}, then http://localhost:3000"
        fi
        if [[ ${_OBS_INFLUX_READY} -eq 1 ]]; then
            log_info "InfluxDB:  ${INFLUX_HOST} (org anolis, bucket anolis, retention ${OBSERVABILITY_RETENTION})"
        fi
    fi

    if [[ "${ARCH}" != "x86_64" ]]; then
        local hostname_display
        hostname_display=$(hostname)
        log_info "Hostname: ${hostname_display}"
        if [[ ${on_network} -eq 1 ]]; then
            log_info "Access:   http://${hostname_display}.local:${port}"
        fi
    fi

    # Deliberately prints the path, never the token — installs are routinely piped
    # through `tee` into a logfile, and a secret must not land there.
    if _config_sets_api_token; then
        log_warn "API token: the http.auth_token in ${PREFIX}/config/runtime.yaml, not ${RUNTIME_ENV_FILE} (see the auth warning above)"
    elif [[ -f "${RUNTIME_ENV_FILE}" ]]; then
        log_info "API token: ${RUNTIME_ENV_FILE} (read it with: sudo cat ${RUNTIME_ENV_FILE})"
        log_info "           Clients must send it as: Authorization: Bearer <token>"
        log_info "           This includes requests from the device itself, unless http.auth_exempt_loopback is true."
    fi

    if [[ ${RUNTIME_RESTART_FAILED} -eq 1 ]]; then
        echo ""
        log_err "systemctl restart anolis-runtime failed — the install did NOT succeed."
        log_info "  Why: sudo systemctl status anolis-runtime; sudo journalctl -u anolis-runtime --no-pager -n 50"
        if _running_runtime_is_previous; then
            log_info "  The new files are installed; the runtime still running (pid ${PRE_RESTART_PID}) is the one from before."
        else
            log_info "  The new files are installed; see systemctl status for what is running now."
        fi
        if [[ -f "${PREFIX}/.prev/anolis-runtime" ]]; then
            log_info "  To go back to the previous install, run this script with --rollback."
        else
            log_info "  There is no previous install to roll back to."
        fi
    elif [[ ${HEALTH_FAILED} -eq 1 ]]; then
        echo ""
        log_err "Runtime did not come up — the install did NOT succeed."
    fi
    if [[ ${SAFE_STATE_UNPLANNABLE} -eq 1 ]]; then
        echo ""
        log_err "safety.safe_state cannot run on this machine's devices (${SAFE_STATE_REFUSED}) — the install did NOT succeed."
        log_info "Fix safety.safe_state in ${PREFIX}/config/runtime.yaml, then run the install again."
    fi
    echo ""
}

# =============================================================================
# Uninstall
# =============================================================================

# Observability data directories present on THIS host, one per line.
#
# The Debian influxdb2 package stores under /var/lib/influxdb; the uninstall text
# used to name /var/lib/influxdb2, which does not exist. Following the printed
# purge verbatim therefore left every byte of recorded telemetry on disk while
# reporting success (#247). Both spellings are probed so the guidance stays right
# if the package layout ever changes, and only what exists is reported.
#
# ANOLIS_DATA_ROOT_PREFIX exists so this is testable without touching real paths.
# True when install.sh provisioned observability on this host.
_obs_provisioned() {
    [[ -d "${GRAFANA_DROPIN_DIR}" || -f /etc/apt/sources.list.d/influxdata.list ]]
}

_observability_data_dirs() {
    local prefix="${ANOLIS_DATA_ROOT_PREFIX:-}"
    local candidate
    for candidate in /var/lib/influxdb /var/lib/influxdb2 /var/lib/grafana /root/.influxdbv2; do
        [[ -e "${prefix}${candidate}" ]] && printf '%s\n' "${prefix}${candidate}"
    done
    return 0
}

# Print the canonical path of a prefix that root may write under, or refuse:
# non-zero, "<$2>: <reason>" on stderr. Empty, relative and control-character
# input is refused before canonicalizing (realpath would resolve a relative
# path against $PWD, and $( ) strips a trailing newline). A symlink is refused
# rather than followed, tested on the lexically normalized path so `link/.`
# and `link/x/..` count. The canonical path must then have at least two
# components and must not be $HOME or hold it.
_checked_prefix() {
    local p="${1:-}" refuse="$2"
    if [[ -z "${p}" || "${p}" != /* || "${p}" == *[[:cntrl:]]* ]]; then
        log_err "${refuse}: not a plain absolute path" >&2
        return 1
    fi
    if [[ -L "$(realpath -m -s -- "${p}")" ]]; then
        log_err "${refuse}: it is a symlink" >&2
        return 1
    fi
    local real home
    real=$(realpath -m -- "${p}") || { log_err "${refuse}: cannot resolve it" >&2; return 1; }
    home=$(realpath -m -- "${HOME:-/}")
    if [[ "${real}" != /*/* ]]; then
        log_err "${refuse}: it resolves to ${real}, the root or a top-level directory" >&2
        return 1
    fi
    if [[ "${home}" == "${real}" || "${home}" == "${real}"/* ]]; then
        log_err "${refuse}: it is or holds \$HOME (${home})" >&2
        return 1
    fi
    printf '%s' "${real}"
}

# Install and rollback chmod and chown ${PREFIX}/bin/* as root, and install
# chowns ${PREFIX} recursively, so an empty prefix or `/` would hand the
# system's /bin to the service user (#335). Neither removes the prefix, so a
# prefix that is its own mount is still a place to install into; only the
# uninstall guard below refuses mounts.
check_prefix() {
    _checked_prefix "${PREFIX}" "$1" >/dev/null || exit 1
}

# Print the canonical path of an install prefix that is safe to remove
# recursively, or refuse: non-zero, reason on stderr. The uninstall runs as
# root, so a wrong prefix must never reach rm. On top of _checked_prefix, the
# canonical path must have no mount at or below it (rm -rf would empty the
# mount, and a bind mount's source with it), and must hold bin/anolis-runtime.
#
# ANOLIS_MOUNTINFO exists so the mount check is testable without mounting.
_removable_prefix() {
    local p="${1:-}"
    local refuse="refusing to remove '${p}'"
    local real
    real=$(_checked_prefix "${p}" "${refuse}") || return 1
    local mountinfo="${ANOLIS_MOUNTINFO:-/proc/self/mountinfo}" mnt
    if [[ ! -r "${mountinfo}" ]]; then
        log_err "${refuse}: cannot read the mount table ${mountinfo}" >&2
        return 1
    fi
    while read -r _ _ _ _ mnt _; do
        mnt=$(printf '%b' "${mnt}")
        if [[ "${mnt}" == "${real}" || "${mnt}" == "${real}"/* ]]; then
            log_err "${refuse}: ${mnt} is mounted at or below it" >&2
            return 1
        fi
    done <"${mountinfo}"
    if [[ ! -f "${real}/bin/anolis-runtime" ]]; then
        log_err "${refuse}: no bin/anolis-runtime, so not an anolis install" >&2
        return 1
    fi
    printf '%s' "${real}"
}

# True when the directory $1 holds any file but the marker the install wrote at
# its top, or cannot be walked to the end. Two walks, so that the marker is told
# by its depth and not by a -path pattern, which a prefix with glob characters
# would widen.
_holds_files() {
    local found
    found=$(find "$1" -mindepth 2 ! -type d -print -quit 2>/dev/null \
        && find "$1" -mindepth 1 -maxdepth 1 ! -type d ! \( -type f -size 0 -name "${STORE_MARKER}" \) -print -quit 2>/dev/null) || return 0
    [[ -n "${found}" ]]
}

# Refuse an uninstall that would delete recorded runtime data: only
# <prefix>/anolis-data is kept, and runtime.data_dir can name another directory
# under the prefix (#1155). $1 is the canonical prefix. Changes nothing.
#
# Two looks. The directory the installed config names counts with any file in
# it, except where it is one the install itself fills, such as config/; there,
# and everywhere else under the prefix, a run journal or a latched stop counts.
# The second look needs no config, so it also finds the data of an earlier
# data_dir, and of a config that is gone.
#
# It runs before the units are stopped and again after, for what the runtime
# wrote in between. $2 says what has been done so far, and $3, when given, how to
# go back.
_refuse_data_in_prefix() {
    local prefix="$1" state="$2" back="${3:-}"
    local cfg="$1/config/runtime.yaml" dd="" reason="" dir real parent
    local -a dirs=() found=() kept=()
    local own='^(/(bin|config(/providers)?|projects(/[^/]+(/(config|behaviors))?)?|\.prev(/.*)?|observability(/grafana(/.*)?)?|telemetry-export(/venv(/.*)?)?))?$'

    if [[ -e "${cfg}" || -L "${cfg}" ]]; then
        if [[ ! -f "${cfg}" || ! -r "${cfg}" ]]; then
            reason="it is not a file that can be read"
        elif ! reason=$(_yaml_block_check "${cfg}" data_dir runtime); then
            reason="the installer's reader failed (awk)"
        elif [[ -z "${reason}" && -n "$(_yaml_block_value "${cfg}" runtime data_dir present)" ]]; then
            dd=$(_yaml_block_value "${cfg}" runtime data_dir)
            # The runtime reads a null as the text "null", not as no data_dir.
            case "${dd}" in
                "" | "~" | null | Null | NULL) reason="runtime.data_dir is empty or null" ;;
            esac
        fi
        if [[ -n "${reason}" ]]; then
            log_err "uninstall: cannot tell from ${cfg} where the runtime keeps its data: ${reason}; ${state}"
            log_info "The installer has no YAML parser. Write that part more plainly, and run --uninstall again."
            log_info "Or move that file out of ${prefix}: without it, the uninstall looks for run journals and latched stops under ${prefix} itself."
            [[ -z "${back}" ]] || log_info "${back}"
            exit 1
        fi
        # As the runtime resolves it: beside the config, or beside the file the
        # config is a link to, when it is not absolute, and .. before any link.
        dd="${dd:-anolis-data}"
        [[ "${dd}" == /* ]] || dd="$(dirname -- "$(realpath -m -- "${cfg}")")/${dd}"
    fi

    # runs/ and estop/ too, for one that is a link to somewhere else.
    for dir in ${dd:+"${dd}" "${dd}/runs" "${dd}/estop"} "${prefix}"/anolis-data{,/runs,/estop}; do
        real=$(realpath -mL -- "${dir}") || die "uninstall: cannot resolve ${dir}; ${state}${back:+. ${back}}"
        [[ -d "${real}" && "${real}/" == "${prefix}/"* && "${real}/" != "${prefix}/anolis-data/"* ]] || continue
        [[ "${dir##*/}" == @(runs|estop) || ! "${real#"${prefix}"}" =~ ${own} ]] || continue
        ! _holds_files "${real}" || dirs+=("${real}")
    done

    # From inside the prefix, so that no pattern holds its name. NUL-separated,
    # with a last entry that says the search got to the end. In the C locale a
    # pattern matches any byte.
    mapfile -d '' -t found < <(cd -- "${prefix}" && LC_ALL=C find . -regextype posix-extended -path ./anolis-data -prune -o ! -type d \
        -regex '.*/(estop/[^/]*\.json|runs/(index\.jsonl|[^/]*\.events\.jsonl))' -printf '%h\0' && printf 'end\0')
    [[ ${#found[@]} -gt 0 && "${found[-1]}" == end ]] \
        || die "uninstall: could not search ${prefix} for run journals and latched stops; ${state}${back:+. ${back}}"
    unset 'found[-1]'
    dirs+=("${found[@]/#./"${prefix}"}")

    [[ ${#dirs[@]} -gt 0 ]] || return 0
    log_err "uninstall: ${prefix} holds recorded data outside ${prefix}/anolis-data, the one directory an uninstall keeps; ${state}"
    if [[ "${state}" != stopped* ]]; then
        log_info "Stop the runtime first, and leave it stopped: without its data it cannot record the open run, and it can start without a latched stop."
        log_info "  systemctl stop anolis-runtime"
    fi
    log_info "Move this out of ${prefix}, or delete it if you do not need it, and run --uninstall again:"
    mapfile -d '' -t dirs < <(printf '%s\0' "${dirs[@]}" | LC_ALL=C sort -zu)
    for dir in "${dirs[@]}"; do
        # Moving a directory takes the runs/ and estop/ in it along.
        for parent in "${kept[@]}"; do
            [[ "${dir}" != "${parent}"/* ]] || continue 2
        done
        kept+=("${dir}")
        # A name that does not print as it is, as the shell would take it.
        [[ "${dir}" != *[[:cntrl:]]* ]] || dir=$(printf '%q' "${dir}")
        log_info "  ${dir}"
    done
    [[ -z "${back}" ]] || log_info "${back}"
    exit 1
}

# Remove the install prefix, keeping recorded runtime data (#304). The run
# journal lives at <prefix>/anolis-data; an uninstall must not silently destroy
# it -- the same contract the observability data has further down. A journal
# holding any file is moved aside, the prefix is removed as one canonical path,
# and the journal is moved back. One holding only empty directories, such as
# the runs/ the runtime creates at startup, is empty and goes with the prefix
# (#328); so is one whose only file is the empty marker the install itself
# wrote at its top (#1147). Empty means the walk finished and found no other file: a
# find that fails partway keeps the journal. Prints the kept directory (if any)
# on stdout.
# Pure: acts on the path given, so the bats suite can cover it without root.
_remove_prefix_keeping_data() {
    local prefix
    prefix=$(_removable_prefix "${1:-}") || return 1
    local data="${prefix}/anolis-data"
    if [[ ! -d "${data}" || -L "${data}" ]] || ! _holds_files "${data}"; then
        rm -rf --one-file-system -- "${prefix}"
        return
    fi
    local owner mode aside
    owner=$(stat -c '%u:%g' -- "${prefix}") && mode=$(stat -c '%a' -- "${prefix}") || return 1
    aside=$(mktemp -d "${prefix%/*}/.anolis-data.XXXXXX") || return 1
    if ! mv -- "${data}" "${aside}/"; then
        rmdir -- "${aside}"
        log_err "could not move the run journal aside; nothing was removed" >&2
        return 1
    fi
    if ! { rm -rf --one-file-system -- "${prefix}" && mkdir -- "${prefix}" && mv -- "${aside}/anolis-data" "${prefix}/"; }; then
        log_err "uninstall stopped partway: the run journal is at ${aside}/anolis-data" >&2
        return 1
    fi
    rmdir -- "${aside}"
    if ! { chown -- "${owner}" "${prefix}" && chmod -- "${mode}" "${prefix}"; }; then
        log_warn "could not restore ${owner} mode ${mode} on ${prefix}" >&2
    fi
    printf '%s' "${data}"
}

# The units install.sh writes. An uninstall acts on these and on no other
# anolis-*.service: the workbench's anolis-workbench.service is not ours (#544).
readonly INSTALL_UNITS=(anolis-runtime.service anolis-telemetry-export.service)

# _unit_prefix <unit file>: the install prefix the unit runs from, from its
# WorkingDirectory or, failing that, the binary in its ExecStart, as
# phase_systemd and the telemetry-export unit write them. Non-zero when neither
# names one.
_unit_prefix() {
    local unit="$1" value exe
    value=$(sed -n 's/^WorkingDirectory=//p' "${unit}" | head -n 1)
    if [[ -z "${value}" ]]; then
        exe=$(sed -n 's/^ExecStart=//p' "${unit}" | head -n 1)
        exe=${exe%% *}
        case "${exe}" in
            */bin/anolis-runtime) value=${exe%/bin/anolis-runtime} ;;
            */telemetry-export/*) value=${exe%%/telemetry-export/*} ;;
        esac
    fi
    [[ "${value}" == /* ]] || return 1
    realpath -m -s -- "${value}"
}

do_uninstall() {
    log_info "Uninstalling anolis from ${PREFIX}..."

    # Refuse before anything is stopped: a prefix that is not provably an
    # install is not touched at all.
    local real_prefix=""
    if [[ -e "${PREFIX}" || -L "${PREFIX}" ]]; then
        real_prefix=$(_removable_prefix "${PREFIX}") \
            || die "uninstall: ${PREFIX} is not a removable install prefix; nothing was changed"
    fi

    # The units and the secrets are the host's, not the prefix's. Refuse when
    # an install.sh unit runs from another prefix, so a typo for a live
    # install's prefix stops nothing and deletes no token (#544). A prefix that
    # no longer exists but that its units name is still uninstalled (#339).
    local want name unit owner
    want=$(realpath -m -s -- "${PREFIX}")
    for name in "${INSTALL_UNITS[@]}"; do
        unit="${SYSTEMD_DIR}/${name}"
        [[ -f "${unit}" ]] || continue
        owner=$(_unit_prefix "${unit}") \
            || die "uninstall: cannot tell which prefix ${unit} runs from; nothing was changed"
        [[ "${owner}" == "${want}" ]] \
            || die "uninstall: ${name} runs the install at ${owner}, not ${PREFIX}; nothing was changed (to remove that install: --uninstall --prefix ${owner})"
    done

    [[ -z "${real_prefix}" ]] || _refuse_data_in_prefix "${real_prefix}" "nothing was changed"

    # Stop every service, look again for what the runtime recorded until then
    # (#1155), and only then remove anything.
    local -a stopped=() running=()
    for name in "${INSTALL_UNITS[@]}"; do
        [[ -f "${SYSTEMD_DIR}/${name}" ]] || continue
        if systemctl stop "${name}" 2>/dev/null; then stopped+=("${name}"); else running+=("${name}"); fi
    done
    if [[ -n "${real_prefix}" && $((${#running[@]} + ${#stopped[@]})) -gt 0 ]]; then
        _refuse_data_in_prefix "${real_prefix}" \
            "${running[*]:+could not stop ${running[*]}, }${stopped[*]:+stopped ${stopped[*]}, }and removed nothing" \
            "${stopped[*]:+To keep the install instead, leave the data where it is and start what was running again: systemctl start ${stopped[*]}}"
    fi
    for name in "${INSTALL_UNITS[@]}"; do
        unit="${SYSTEMD_DIR}/${name}"
        [[ -f "${unit}" ]] || continue
        systemctl disable "${name}" 2>/dev/null || true
        rm -f "${unit}"
    done
    systemctl daemon-reload 2>/dev/null || true
    for unit in "${SYSTEMD_DIR}"/anolis-*.service; do
        [[ -f "${unit}" ]] || continue
        name=$(basename "${unit}")
        log_info "Kept: ${name}, which install.sh did not write. To remove it:"
        log_info "  systemctl disable --now ${name} && rm ${unit} && systemctl daemon-reload"
    done

    # Remove installation directory, keeping the run journal (#304).
    if [[ -d "${PREFIX}" ]]; then
        local kept_runs
        kept_runs=$(_remove_prefix_keeping_data "${PREFIX}") \
            || die "uninstall: could not remove ${PREFIX}"
        if [[ -n "${kept_runs}" ]]; then
            log_ok "removed ${PREFIX} contents (kept ${kept_runs})"
            log_info "Kept: the run journal in ${kept_runs}"
            log_info "Full purge (DESTROYS recorded runs):"
            log_info "  rm -rf ${PREFIX}"
        else
            log_ok "removed ${PREFIX}"
        fi
    fi

    # Secrets live outside ${PREFIX}, so they survive the rm -rf above. The
    # InfluxDB credentials go only when observability is not provisioned: the
    # instance below is kept, and a reinstall cannot mint tokens for it
    # without them (#469).
    local secrets=("${TELEMETRY_ENV_FILE}" "${RUNTIME_ENV_FILE}" "${WORKBENCH_TOKEN_FILE}")
    local kept_creds=() secret
    for secret in "${OBSERVABILITY_ENV_FILE}" "${GRAFANA_ENV_FILE}" "${INFLUX_SETUP_FILE}" \
        "${OBSERVABILITY_ENV_FILE}".new "${OBSERVABILITY_ENV_FILE}".replaced-*; do
        if _obs_provisioned; then
            [[ -f "${secret}" ]] && kept_creds+=("${secret}")
        else
            secrets+=("${secret}")
        fi
    done
    for secret in "${secrets[@]}"; do
        if [[ -f "${secret}" ]]; then
            rm -f "${secret}"
            log_ok "removed ${secret}"
        fi
    done
    rmdir /etc/anolis 2>/dev/null || true

    # Observability (#162): stop what we enabled and remove what we
    # provisioned. The apt packages and the DATA are deliberately kept — an
    # uninstall must not silently destroy recorded telemetry.
    if _obs_provisioned; then
        systemctl disable --now grafana-server 2>/dev/null || true
        systemctl disable --now influxdb 2>/dev/null || true
        rm -rf "${GRAFANA_DROPIN_DIR}" "${INFLUX_DROPIN_DIR}"
        rm -f /etc/grafana/provisioning/datasources/influxdb.yml
        rm -f /etc/grafana/provisioning/dashboards/default.yml
        rm -rf /var/lib/grafana/dashboards
        systemctl daemon-reload 2>/dev/null || true
        log_ok "observability: services disabled, provisioning removed"

        # Report the data directories that are actually on THIS host rather than a
        # hardcoded guess. The previous text named /var/lib/influxdb2, which the
        # Debian influxdb2 package does not use -- it stores under
        # /var/lib/influxdb. An operator following the purge verbatim believed
        # they had destroyed the recorded telemetry and in fact left all of it on
        # disk (#247). Deriving it means the instruction cannot go stale again if
        # the package layout changes.
        local kept_data=()
        mapfile -t kept_data < <(_observability_data_dirs)

        if [[ ${#kept_creds[@]} -gt 0 ]]; then
            log_info "Kept: the InfluxDB credentials in ${kept_creds[*]}; a reinstall reuses them"
        fi

        if [[ ${#kept_data[@]} -gt 0 ]]; then
            log_info "Kept: influxdb2/grafana packages, and the recorded data in ${kept_data[*]}"
            log_info "Full purge (DESTROYS recorded data):"
            log_info "  apt-get purge influxdb2 influxdb2-cli grafana influxdata-archive-keyring"
            log_info "  rm -rf ${kept_data[*]}"
        else
            log_info "Kept: influxdb2/grafana packages. No data directories found on this host."
            log_info "Full purge:"
            log_info "  apt-get purge influxdb2 influxdb2-cli grafana influxdata-archive-keyring"
        fi
        # .ucf-dist is left behind by dpkg when the vendor list file was modified;
        # without it a later reinstall can resurrect the vendor repo.
        log_info "  rm -f /etc/apt/sources.list.d/influxdata.list /etc/apt/sources.list.d/influxdata.list.ucf-dist"
        log_info "  rm -f /etc/apt/sources.list.d/grafana.list"
        log_info "  rm -f /etc/apt/keyrings/influxdata-archive.gpg /etc/apt/keyrings/grafana.gpg"
        log_info "  rm -rf /etc/influxdb /etc/grafana   # dpkg leaves these when non-empty"
        log_info "  rm -rf /var/log/grafana"
        if [[ ${#kept_creds[@]} -gt 0 ]]; then
            log_info "  rm -f ${kept_creds[*]}"
        fi
    fi

    log_ok "uninstall complete"
    log_info "Note: system user '${ANOLIS_USER}' was preserved"
}

# =============================================================================
# Rollback: restore the previous binaries backed up by phase_backup
# =============================================================================

# Put the saved project and runtime.yaml in place, from the copies in $1. What
# they replace is moved aside, never deleted.
_restore_state() {
    local staged="$1" removed="$2" cfg="${PREFIX}/config/runtime.yaml" project current
    for project in "${staged}"/projects/*; do
        [[ -e "${project}" || -L "${project}" ]] || continue
        current="${PREFIX}/projects/${project##*/}"
        if [[ -e "${current}" || -L "${current}" ]]; then
            if diff -rq --no-dereference "${project}" "${current}" >/dev/null 2>&1; then
                continue
            fi
            if ! mkdir -p "${removed}/projects" \
                || ! mv --backup=numbered -T -- "${current}" "${removed}/projects/${project##*/}"; then
                die "rollback: binaries restored, but could not move ${current} aside; run --rollback again"
            fi
            log_info "rollback: moved the newer ${current} to ${removed}/projects/${project##*/}"
        fi
        mv -T -- "${project}" "${current}" || die "rollback: binaries restored, but could not put ${current} back; run --rollback again"
        log_ok "restored ${current} from .prev/"
    done
    if [[ ! -f "${staged}/runtime.yaml" ]]; then
        log_warn "rollback: this backup holds no runtime.yaml; ${cfg} is left as it is"
    elif ! cmp -s "${staged}/runtime.yaml" "${cfg}"; then
        # A copy, then a rename over it: a rollback that is stopped here must
        # still find the newer file, to know where the data is.
        if [[ -f "${cfg}" ]]; then
            local aside; aside="${cfg}.replaced-$(date -u +%Y%m%dT%H%M%SZ)"
            cp -pL --backup=numbered -- "${cfg}" "${aside}" || die "rollback: binaries and project restored, but could not set ${cfg} aside; run --rollback again"
            log_info "config: replacing ${cfg}; the previous file is at ${aside}"
        fi
        mv -f -- "${staged}/runtime.yaml" "${cfg}" || die "rollback: binaries and project restored, but could not put ${cfg} back; run --rollback again"
        log_ok "restored ${cfg} from .prev/"
    fi
}

# Where the data of a config with the data_dir $1 is: the path, or for an absent
# or relative one, the place beside ${PREFIX}/config/runtime.yaml or under the
# prefix that holds it.
_data_dir_meant() {
    [[ "$1" == /* ]] && { printf '%s' "$1"; return; }
    _relative_data_dir "${PREFIX}/config/runtime.yaml" "${1:-anolis-data}" preserved
}

# The run history, and a software stop that is latched, are in the data
# directory, so a restored config ($1) that names another one would start the
# runtime without them. Keep the directory in use unless only the saved one
# holds data. The choice is always written out: a runtime reads an absent or
# relative data_dir beside its config, wherever the data is.
_keep_data_dir() {
    local cfg="$1" current="${PREFIX}/config/runtime.yaml" now saved written use text
    ! cmp -s "${cfg}" "${current}" || return 0
    # The reader sees no key in a block written on one line, and a guess could
    # leave a latched stop behind.
    if grep -qE '^runtime:[[:space:]]*[^[:space:]#]' "${current}" 2>/dev/null; then
        die "rollback: cannot read runtime.data_dir from the one-line runtime block in ${current}; write it as a block, with data_dir on a line of its own, and run --rollback again"
    fi
    written=$(_yaml_block_value "${cfg}" runtime data_dir)
    saved=$(_data_dir_meant "${written}")
    now="${saved}"
    if [[ -f "${current}" ]]; then
        now=$(_data_dir_meant "$(_yaml_block_value "${current}" runtime data_dir)")
    fi
    use="${now}"
    if ! _holds_runtime_data "${now}" && _holds_runtime_data "${saved}"; then use="${saved}"; fi

    if [[ "${written}" != "${use}" ]]; then
        text="${use}"
        [[ "${use}" =~ ^[A-Za-z0-9/._-]+$ ]] || text="'${use//\'/\'\'}'"
        if ! _set_runtime_data_dir "${cfg}" "${text}" \
            || [[ "$(_yaml_block_value "${cfg}" runtime data_dir)" != "${use}" ]]; then
            log_warn "rollback: could not set runtime.data_dir to ${use} in the restored runtime.yaml. Set it by hand and restart anolis-runtime, or the runtime starts without the run history and any latched stop there"
            return 0
        fi
    fi
    if [[ "${now}" == "${saved}" ]]; then
        return 0
    elif [[ "${use}" == "${saved}" ]]; then
        log_warn "rollback: runtime.data_dir is ${saved} again; ${now}, which the newer runtime.yaml named, holds no data that can be read now. If it is on a disk that is not mounted, its run history and any latched stop are not used"
    elif _holds_runtime_data "${saved}"; then
        log_warn "rollback: keeping runtime.data_dir at ${now}; ${saved}, which the saved runtime.yaml named, also holds data, and is not used"
    else
        log_info "rollback: keeping runtime.data_dir at ${now}; the saved runtime.yaml named ${saved}"
    fi
}

do_rollback() {
    log_info "Rolling back the install in ${PREFIX}..."
    if [[ ${NO_START} -eq 1 ]]; then
        # A flag for an install. A rollback always restarts, so it also checks.
        log_warn "rollback: --no-start does not apply to --rollback, which restarts the runtime"
        NO_START=0
    fi

    [[ -f "${PREFIX}/.prev/anolis-runtime" ]] \
        || die "nothing to roll back: ${PREFIX}/.prev/anolis-runtime not found (no previous install was backed up)"

    _print_rollback_target

    local name removed="${PREFIX}/.prev/meta/removed" known=0
    ! _prev_is_one_version || known=1
    # Every copy is made before anything is replaced, so one that fails leaves
    # the install as it was. ${staged} never holds the only copy of anything.
    # The project and runtime.yaml go back only with the binaries they were
    # saved with.
    local state="${PREFIX}/.prev/state" staged="${PREFIX}/.rollback" d with_state=0
    [[ ${known} -eq 0 || ! -d "${state}" ]] || with_state=1
    if [[ ${with_state} -eq 1 ]]; then
        for d in bin projects config .prev; do
            [[ ! -L "${PREFIX}/${d}" ]] || die "rollback: ${PREFIX}/${d} is a symlink; replace it with the directory it points to, then run --rollback again. Nothing was changed"
        done
    fi
    rm -rf "${staged}"
    if ! mkdir -m 700 "${staged}" || ! mkdir "${staged}/bin" || ! _copy_files "${PREFIX}/.prev" "${staged}/bin" \
        || { [[ ${with_state} -eq 1 ]] && ! cp -a "${state}/." "${staged}/"; }; then
        rm -rf "${staged}"
        die "rollback: could not copy the backup in ${PREFIX}/.prev. Nothing was changed"
    fi
    chmod 700 "${staged}"  # cp -a gave it the mode of state/
    if [[ -f "${staged}/runtime.yaml" ]] && ! ( _keep_data_dir "${staged}/runtime.yaml" ); then
        rm -rf "${staged}"
        die "rollback: could not prepare runtime.yaml. Nothing was changed"
    fi

    mkdir -p "${PREFIX}/bin"
    mv -f -- "${staged}"/bin/* "${PREFIX}/bin/" || die "rollback: failed to restore binaries from ${PREFIX}/.prev/; run --rollback again"
    if [[ ${with_state} -eq 1 ]]; then
        _restore_state "${staged}" "${removed}"
    else
        log_warn "rollback: restored binaries only; projects/ and config/runtime.yaml are left as the newer install had them, and may not fit this version"
    fi
    rm -rf "${staged}"
    while IFS= read -r name; do
        if [[ ${known} -eq 0 ]]; then
            log_warn "rollback: left ${name} in ${PREFIX}/bin; the restored version may not have had it"
            continue
        fi
        # Moved, not deleted, and never over an earlier one: it may have been
        # put there by hand.
        if ! mkdir -p "${removed}" || ! mv --backup=numbered -- "${PREFIX}/bin/${name}" "${removed}/"; then
            log_warn "rollback: could not move ${name} out of ${PREFIX}/bin"
            continue
        fi
        log_info "rollback: moved ${name} to ${removed}/; the restored version did not have it"
        if grep -qE "(^|[^A-Za-z0-9_-])${name}([^A-Za-z0-9_.-]|$)" "${PREFIX}/config/runtime.yaml" 2>/dev/null; then
            log_warn "rollback: ${PREFIX}/config/runtime.yaml names ${name}; remove that provider from it, or copy the file back from ${removed}/"
        fi
    done < <(_binaries_not_in "${PREFIX}/.prev")
    chmod +x "${PREFIX}"/bin/* 2>/dev/null || true
    chown "${ANOLIS_USER}:${ANOLIS_USER}" "${PREFIX}"/bin/* 2>/dev/null || true
    log_ok "restored binaries from .prev/"
    _warn_config_api_token

    # manifest.json is the operator's record of what is installed, and the next
    # backup copies it into .prev/meta, so it must follow the binaries (#345).
    if [[ -f "${PREFIX}/.prev/meta/manifest.json" ]]; then
        if cp "${PREFIX}/.prev/meta/manifest.json" "${PREFIX}/manifest.json"; then
            chown "${ANOLIS_USER}:${ANOLIS_USER}" "${PREFIX}/manifest.json" 2>/dev/null || true
            log_ok "restored manifest.json from .prev/"
        else
            log_warn "rollback: could not restore manifest.json from .prev/meta/; ${PREFIX}/manifest.json still describes the newer install"
        fi
    elif [[ -f "${PREFIX}/manifest.json" ]]; then
        log_warn "rollback: no manifest saved with this backup; ${PREFIX}/manifest.json still describes the newer install"
    fi

    if command -v systemctl >/dev/null 2>&1 \
        && [[ -f "${SYSTEMD_DIR}/anolis-runtime.service" ]]; then
        systemctl restart anolis-runtime.service \
            || die "rollback: binaries restored but 'systemctl restart anolis-runtime' failed"
        log_ok "restarted anolis-runtime.service"
        phase_health
    else
        log_warn "systemd unit not found — binaries restored, restart the runtime manually"
    fi

    # As for an install (#1250): the files are back, and nothing more is undone.
    if _install_failed; then
        local why
        if [[ ${SAFE_STATE_UNPLANNABLE} -eq 1 ]]; then
            why="safety.safe_state cannot run on this machine's devices (${SAFE_STATE_REFUSED})"
            log_info "Fix safety.safe_state in ${PREFIX}/config/runtime.yaml, then: sudo systemctl restart anolis-runtime"
        else
            why="${HEALTH_FAILED_WHY:-the health check got no status from the runtime within ${HEALTH_TIMEOUT} s}"
            [[ -n "${HEALTH_FAILED_WHY}" ]] || log_info "It may still be starting. Look again in a few minutes: sudo systemctl status anolis-runtime"
            log_info "Another --rollback would restore the same version. If this one does not come up, install a version that works."
        fi
        [[ ${with_state} -eq 1 ]] || die "rollback: only the binaries are the previous version's, and ${why}. projects/ and config/runtime.yaml are the newer install's, which may be the cause"
        die "rollback: the previous version is in place, but ${why}"
    fi
    if [[ ${HEALTH_NOT_CHECKED} -eq 1 ]]; then
        log_warn "rolled back — health NOT checked (${HEALTH_NOT_CHECKED_WHY})"
        return
    fi
    log_ok "rollback complete"
}

# =============================================================================
# Dry run wrapper
# =============================================================================

dry_run_phase() {
    local phase_name="$1"
    log_info "[dry-run] would execute: ${phase_name}"
}

# =============================================================================
# Stage: build an offline bundle from a local config
#
# Dev-side (no root, no install): given a config directory (a machine-profile +
# its configs + behaviors — e.g. a tweaked copy of an example), fetch the pinned
# component binaries, render production configs, and package a self-contained
# bundle that `install.sh --local` installs offline. Generic over whatever
# providers the machine-profile declares.
# =============================================================================

# The canonical single service unit, shipped with install.sh (not the examples
# repo). The runtime supervises providers as child subprocesses, so there are no
# per-provider units.
# Unquoted heredoc so ${PREFIX} expands — the unit must point at the actual
# install prefix (--prefix), not a hardcoded /opt/anolis. Backticks in the
# comment are escaped so they are not treated as command substitution.
emit_systemd_unit() {
    cat <<UNIT
# Canonical Anolis service unit — ONE unit for the whole stack.
#
# The runtime spawns and supervises each provider as a child subprocess (per the
# \`providers:\` block in runtime.yaml), over the child's stdin/stdout. Providers
# are NOT independent systemd services. Do not add per-provider units or \`Wants=\`
# them; that double-spawns each provider and contends for its hardware. The
# provider children run as this unit's user, with that user's groups: granting
# device access is the platform's host prep, not this unit (anolis#318).
[Unit]
Description=Anolis Runtime
After=network.target

[Service]
Type=simple
User=${ANOLIS_USER}
Group=${ANOLIS_USER}
# Injects ANOLIS_API_TOKEN. Read by systemd as root, so the secret stays out of
# runtime.yaml (which is world-readable and preserved across upgrades).
EnvironmentFile=${RUNTIME_ENV_FILE}
# The installed runtime.yaml names runtime.data_dir (#562), so the data dir no
# longer depends on this. It stays so that anything else relative resolves
# where it did, and the service never starts in / (#302).
WorkingDirectory=${PREFIX}
ExecStart=${PREFIX}/bin/anolis-runtime --config ${PREFIX}/config/runtime.yaml
Restart=on-failure
RestartSec=5
StandardOutput=journal
StandardError=journal

[Install]
WantedBy=multi-user.target
UNIT
}

# curl for GitHub, with GITHUB_TOKEN when there is one. The header goes to curl
# on stdin (-H @-), as in _runtime_curl, so `ps` does not show it (#96).
_github_curl() {
    if [[ -z "${GITHUB_TOKEN:-}" ]]; then
        curl "$@"
        return
    fi
    curl -H @- "$@" <<< "Authorization: Bearer ${GITHUB_TOKEN}"
}

# Download one release asset into <dir>.
_stage_fetch() {
    local repo="$1" tag="$2" asset="$3" dir="$4"
    if ! _github_curl -fsSL -o "${dir}/${asset}" \
        "https://github.com/${repo}/releases/download/${tag}/${asset}"; then
        log_err "stage: failed to download ${asset} from ${repo} ${tag}"
        log_info "Check the release exists: https://github.com/${repo}/releases/tag/${tag}"
        log_info "If GitHub is rate-limiting unauthenticated downloads, set GITHUB_TOKEN and retry."
        log_info "Fully offline? Build a bundle elsewhere with --stage and install it here with --local."
        exit 1
    fi
    # Release tarballs (#408) and the bundled install.sh (#508) are checked
    # against the release's SHA256SUMS. install.sh is listed there from
    # anolis 0.1.50 (#449); an older release gets a warning, not a refusal.
    if [[ "${asset}" == *.tar.gz ]]; then
        _stage_verify_sha256 "${repo}" "${tag}" "${asset}" "${dir}"
    elif [[ "${asset}" == install.sh ]]; then
        _stage_verify_sha256 "${repo}" "${tag}" "${asset}" "${dir}" warn-unlisted
    fi
}

# Check a downloaded tarball against its release's SHA256SUMS. A mismatch, a
# release with no SHA256SUMS, a SHA256SUMS with no entry for the tarball, and
# any other failure to fetch it are all fatal: nothing is used unverified
# (#408). Every release the current pins name publishes complete sums; an
# older release that does not cannot be staged online. An air-gapped install
# uses --local with a bundle staged elsewhere, which does not download.
#
# With $5 = warn-unlisted (install.sh, #508), a release with no SHA256SUMS
# or no line for the asset warns, naming the version, and the asset is used:
# releases through anolis 0.1.49 do not list install.sh. anolis-workbench's
# release_verify.py does the same, and anolis-workbench#533 tracks refusing.
# A mismatch, or any other failure to fetch SHA256SUMS, is still fatal.
_stage_verify_sha256() {
    local repo="$1" tag="$2" asset="$3" dir="$4" unlisted="${5:-die}"
    local unverified="${asset} not verified: ${repo##*/} ${tag} predates ${asset} in SHA256SUMS"
    local sums="${dir}/${asset}.SHA256SUMS" expected actual code rc=0
    code=$(_github_curl -fsSL -w '%{http_code}' -o "${sums}" \
        "https://github.com/${repo}/releases/download/${tag}/SHA256SUMS") || rc=$?
    if [[ "${rc}" -ne 0 ]]; then
        rm -f "${sums}"
        if [[ "${code}" == "404" ]]; then
            if [[ "${unlisted}" == warn-unlisted ]]; then
                log_warn "stage: ${unverified}"
                return 0
            fi
            die "stage: ${repo} ${tag} publishes no SHA256SUMS; refusing to use ${asset} unverified"
        fi
        die "stage: could not fetch SHA256SUMS for ${repo} ${tag} (curl exit ${rc}, HTTP ${code:-000}); refusing to use ${asset} unverified"
    fi
    expected=$(awk -v a="${asset}" '$2 == a || $2 == "*" a { print $1; exit }' "${sums}")
    rm -f "${sums}"
    if [[ -z "${expected}" ]]; then
        if [[ "${unlisted}" == warn-unlisted ]]; then
            log_warn "stage: ${unverified}"
            return 0
        fi
        die "stage: SHA256SUMS of ${repo} ${tag} has no entry for ${asset}; refusing to use it unverified"
    fi
    actual=$(sha256sum "${dir}/${asset}" | awk '{print $1}')
    if [[ "${actual}" != "${expected}" ]]; then
        die "stage: ${asset} does not match SHA256SUMS of ${repo} ${tag}: expected ${expected}, got ${actual}"
    fi
}

# Tools needed to build a bundle from a config (staging / online install).
stage_check_deps() {
    local tool
    for tool in curl tar python3 sha256sum; do
        command -v "${tool}" >/dev/null 2>&1 \
            || die "'${tool}' is required to build a bundle from a config"
    done
    python3 -c 'import yaml' 2>/dev/null \
        || die "python3 'pyyaml' is required to build from a config (pip install pyyaml)"
}

# The project's directory name is its installed name, and the bundle step
# writes it into the rendered configs as projects/<name>/, as it is: outside
# letters, digits, `.`, `_` and `-` it could change what those configs mean.
_check_project_name() {
    [[ "$1" =~ ^[${_ASCII_ALNUM}._-]+$ ]] \
        || die "project directory name '$1' has characters other than letters, digits, '.', '_' and '-'; rename the directory"
}

# Assemble a bundle (bin + rendered config + systemd + manifest + checksums)
# from the --project config into <dest> for <arch>. Shared by --stage (offline
# build) and config-driven online install. Generic over the profile's providers.
# Sets ASSEMBLED_PROFILE / ASSEMBLED_RUNTIME_VERSION for the caller.
assemble_bundle() {
    local dest="$1" arch="$2"

    [[ -n "${PROJECT_DIR}" ]] || die "--project <config-dir> is required"
    [[ -d "${PROJECT_DIR}" ]] || die "project dir not found: ${PROJECT_DIR}"
    _check_project_name "$(basename "$(cd "${PROJECT_DIR}" && pwd)")"
    local mp="${PROJECT_DIR}/machine-profile.yaml"
    [[ -f "${mp}" ]] || die "machine-profile.yaml not found in ${PROJECT_DIR}"

    local profile
    profile=$(basename "$(cd "${PROJECT_DIR}" && pwd)")

    # Parse components generically from the machine-profile.
    local parsed
    parsed=$(python3 - "${mp}" <<'PY'
import sys, yaml
mp = yaml.safe_load(open(sys.argv[1], encoding="utf-8"))
c = (mp or {}).get("components")
if not c:
    sys.exit("no 'components:' block")
r = c["runtime"]
print(f"runtime\t{r['repo']}\t{r['version']}")
for name, cfg in (c.get("providers") or {}).items():
    print(f"provider\t{name}\t{cfg['repo']}\t{cfg['version']}")
# Optional components (#223): telemetry-export version pin, if declared.
opt = ((c.get("optional") or {}).get("telemetry_export") or {})
if opt.get("version"):
    print(f"optional_telemetry_export\t{opt['version']}")
PY
) || die "could not parse ${mp}"

    local runtime_repo="" runtime_version=""
    local -a p_names=() p_repos=() p_vers=()
    local kind f1 f2 f3
    while IFS=$'\t' read -r kind f1 f2 f3; do
        case "${kind}" in
            runtime)  runtime_repo="${f1}"; runtime_version="${f2}" ;;
            provider) p_names+=("${f1}"); p_repos+=("${f2}"); p_vers+=("${f3}") ;;
            optional_telemetry_export) ASSEMBLED_TELEMETRY_EXPORT_PIN="${f1}" ;;
        esac
    done <<< "${parsed}"
    [[ -n "${runtime_version}" ]] || die "no runtime component in ${mp}"
    ASSEMBLED_PROFILE="${profile}"
    ASSEMBLED_RUNTIME_VERSION="${runtime_version}"

    log_ok "assemble: profile=${profile} arch=${arch} runtime=v${runtime_version} providers=(${p_names[*]-})"

    local dl
    dl=$(mktemp -d)
    mkdir -p "${dest}/bin" "${dest}/systemd"

    # Runtime binary + install.sh (rides in the bundle for later --local).
    _stage_fetch "${runtime_repo}" "v${runtime_version}" "anolis-${runtime_version}-linux-${arch}.tar.gz" "${dl}"
    mkdir -p "${dl}/rt"
    tar -xzf "${dl}/anolis-${runtime_version}-linux-${arch}.tar.gz" -C "${dl}/rt"
    cp "${dl}/rt/bin/anolis-runtime" "${dest}/bin/"
    _stage_fetch "${runtime_repo}" "v${runtime_version}" "install.sh" "${dest}"
    chmod +x "${dest}/install.sh"

    # Provider binaries — generic over the declared providers (no hardcoding).
    local i
    for i in "${!p_names[@]}"; do
        local n="${p_names[$i]}" repo="${p_repos[$i]}" ver="${p_vers[$i]}"
        local asset="anolis-provider-${n}-${ver}-linux-${arch}.tar.gz"
        _stage_fetch "${repo}" "v${ver}" "${asset}" "${dl}"
        mkdir -p "${dl}/p-${n}"
        tar -xzf "${dl}/${asset}" -C "${dl}/p-${n}"
        cp "${dl}/p-${n}/bin/anolis-provider-${n}" "${dest}/bin/"
    done

    # Render production configs (dev-relative → ${PREFIX} absolute; a loopback
    # bind opened to the network unless the profile keeps it).
    if ! python3 - "${PROJECT_DIR}" "${dest}" "${profile}" "${PREFIX}" "${dl}" <<'PY'
import filecmp, os, re, shutil, sys
import yaml
from pathlib import Path
project, out, profile, prefix = sys.argv[1], Path(sys.argv[2]), sys.argv[3], sys.argv[4]
pd = Path(project)
cfg = pd / "config"
# The build-dir group stops at whitespace and quotes, so a rewrite never spans
# lines or opens or closes a string.
pcmd = re.compile(r"\.\./anolis-provider-([a-z0-9-]+)/build/[^/\s\"']+/anolis-provider-([a-z0-9-]+)")
# The last group stops at YAML flow indicators, so an unquoted flow list
# (`args: [--config, ../anolis-projects/...]`) keeps its `,` and `]`.
ppath = re.compile(r"\.\./anolis-projects/projects/([a-z0-9-]+)/(config|behaviors)/([^\s\"',\[\]{}]+)")
beh = pd / "behaviors"
behs = sorted(f for f in beh.iterdir() if f.is_file()) if beh.is_dir() else []


def read(f):
    try:
        return f.read_text(encoding="utf-8")
    except UnicodeDecodeError:
        sys.exit(f"{f.name}: not valid UTF-8; cannot check it for a token")


# #529: the API token is generated per device at install time, into
# /etc/anolis/runtime.env. A literal http.auth_token in a shipped config would
# reach every device installed from the bundle and, since the runtime prefers
# it over ANOLIS_API_TOKEN, shadow each device's own token. Refuse it, naming
# the file and never the value.
#
# The runtime reads YAML with yaml-cpp, and the check must not see less than it
# does. So it walks the node graph, not the loaded data: every top-level `http`
# key and every `auth_token` key in each, duplicates included (PyYAML keeps the
# last of a duplicate key, yaml-cpp the first), and the mappings a `<<` merge
# key brings in. The only value a bundle may hold is a quoted empty string; a
# null (`auth_token:`, `~`, `null`) is refused like any other. A file that does
# not parse cannot be shown to be free of a token, so it is refused too; the
# parser's message is not printed, because it quotes the offending line.
#
# #742: the InfluxDB token is the same kind of per-device secret. The runtime
# takes a non-empty telemetry.influxdb.token over INFLUXDB_TOKEN from
# /etc/anolis/runtime.env, so that key is refused the same way, under a
# top-level `telemetry` key. The flat telemetry.influx_token is refused too: the
# runtime no longer loads a config that has it, but its value would still be a
# token's text in the bundle.
class SelfMerge(Exception):
    pass


def merged(node, seen=()):
    """The (key, value) pairs of a mapping node, with any `<<` merges. A
    mapping that merges itself (`http: &h {<<: *h}`) cannot be resolved."""
    if id(node) in seen:
        raise SelfMerge()
    seen = seen + (id(node),)
    pairs = []
    for k, v in node.value:
        if isinstance(k, yaml.ScalarNode) and k.value == "<<":
            for m in (v.value if isinstance(v, yaml.SequenceNode) else [v]):
                if isinstance(m, yaml.MappingNode):
                    pairs.extend(merged(m, seen))
        else:
            pairs.append((k, v))
    return pairs


# The bundle must not carry a token's text either, whether or not the runtime
# would read it as one, in a comment or a string included. So a line that
# names auth_token anywhere (any case; not as part of a longer name such as
# mqtt_auth_token or auth_token_file) is refused, unless the whole line is
# exactly the key set to an empty quoted string: `auth_token: ""` or
# `auth_token: ''`, indented, with nothing after it. That is block style only:
# the flow form `http: {auth_token: ""}` is refused too.
#
# The flat influx_token gets the same scan (#742). The nested influxdb.token is
# checked by the node walk only: `token` alone is too common a word to scan for.
TOKEN_WORDS = {
    "auth_token": "an API token's text, in a comment or string either; remove it. The install "
    "generates a token per device into /etc/anolis/runtime.env (ANOLIS_API_TOKEN)",
    "influx_token": "an InfluxDB token's text, in a comment or string either; remove it. "
    "--with-observability writes each device's token as INFLUXDB_TOKEN into "
    "/etc/anolis/runtime.env; for an InfluxDB of your own, add that line to the file after the "
    "install and restart anolis-runtime",
}
TOKEN_SCANS = [
    (
        word,
        re.compile(rf"(?<![A-Za-z0-9_]){word}(?![A-Za-z0-9_])", re.IGNORECASE),
        re.compile(rf"[ \t]*{word}:[ \t]*(\"\"|'')[ \t]*"),
        what,
    )
    for word, what in TOKEN_WORDS.items()
]


def check_token_text(text, name):
    for line in re.split(r"\r\n|\r|\n", text):
        for word, found, empty_line, what in TOKEN_SCANS:
            if found.search(line) and not empty_line.fullmatch(line):
                sys.exit(f"{name}: names {word} in a line other than `{word}: \"\"` on its own. A bundle must not carry {what}")


def check_token(text, name):
    try:
        root = yaml.compose(text)
    except yaml.YAMLError as e:
        line = getattr(getattr(e, "problem_mark", None), "line", None)
        where = f" (line {line + 1})" if line is not None else ""
        sys.exit(f"{name}: not valid YAML{where}; cannot check it for a token")
    if not isinstance(root, yaml.MappingNode):
        return
    try:
        check_token_nodes(root, name)
    except SelfMerge:
        sys.exit(f"{name}: a merge key (<<) brings in its own mapping; cannot check it for a token")


def keyed(node, key):
    """The values under `key` in a mapping node, duplicates and merges included."""
    if not isinstance(node, yaml.MappingNode):
        return []
    return [v for k, v in merged(node) if isinstance(k, yaml.ScalarNode) and k.value == key]


def quoted_empty(node):
    return isinstance(node, yaml.ScalarNode) and node.style in ("'", '"') and node.value == ""


def check_token_nodes(root, name):
    for telemetry in keyed(root, "telemetry"):
        found = [("telemetry.influx_token", v) for v in keyed(telemetry, "influx_token")]
        for influxdb in keyed(telemetry, "influxdb"):
            found += [("telemetry.influxdb.token", v) for v in keyed(influxdb, "token")]
        for key, tok in found:
            if quoted_empty(tok):
                continue
            sys.exit(
                f"{name}: sets {key}. A bundle must not carry an InfluxDB token: every device "
                f"installed from it would write with that token, in place of its own. Remove the key "
                f"(a null value is refused too: only \"\" may stand for no token); --with-observability "
                f"writes each device's token as INFLUXDB_TOKEN into /etc/anolis/runtime.env; for an "
                f"InfluxDB of your own, add that line to the file after the install and restart "
                f"anolis-runtime"
            )
    for http in keyed(root, "http"):
        for tok in keyed(http, "auth_token"):
            if quoted_empty(tok):
                continue
            sys.exit(
                f"{name}: sets http.auth_token. A bundle must not carry an API token: every device "
                f"installed from it would accept that token, in place of its own. Remove the key "
                f"(a null value is refused too: only \"\" may stand for no token); the install "
                f"generates a token per device into /etc/anolis/runtime.env (ANOLIS_API_TOKEN)"
            )


# A path inside a YAML comment is rewritten with the rest, but never checked:
# nothing reads it.
def in_comment(text, start):
    line = text[text.rfind("\n", 0, start) + 1:start]
    quote = None
    for i, ch in enumerate(line):
        if quote:
            if ch == quote:
                quote = None
        elif ch in "\"'":
            quote = ch
        elif ch == "#" and (i == 0 or line[i - 1] in " \t"):
            return True
    return False


# A loopback http.bind is opened to the network, where the appliance is used
# from, with auth on: the runtime refuses such a bind without auth (#172).
# auth_enabled is policy, not a secret, so it may ship in a bundle; the token
# is generated per device into /etc/anolis/runtime.env. `network: loopback` in
# the machine profile keeps the bind instead (#525). The keys are found with the
# YAML parser, so quoting, a comment or another block's keys change nothing, and
# the text is edited in place, so the rest of the file ships as written.
LOOPBACK_V4 = re.compile(r"127(\.(25[0-5]|2[0-4][0-9]|1[0-9][0-9]|[1-9]?[0-9])){3}")
YAML_TRUE = {"y", "Y", "yes", "Yes", "YES", "true", "True", "TRUE", "on", "On", "ON"}
YAML_FALSE = {"n", "N", "no", "No", "NO", "false", "False", "FALSE", "off", "Off", "OFF"}


# Matches is_loopback_bind() in core/runtime/config.cpp.
def is_loopback(node):
    return isinstance(node, yaml.ScalarNode) and (
        node.value in ("::1", "localhost") or LOOPBACK_V4.fullmatch(node.value) is not None
    )


def scalar(node):
    return node.value if isinstance(node, yaml.ScalarNode) else None


def http_pairs(text):
    """The (key, value) nodes of each top-level http mapping, with its style."""
    root = yaml.compose(text)
    if not isinstance(root, yaml.MappingNode):
        return []
    return [
        (h.flow_style, [(k, v) for k, v in merged(h) if isinstance(k, yaml.ScalarNode)])
        for h in keyed(root, "http")
        if isinstance(h, yaml.MappingNode)
    ]


def render_bind(c, source):
    edits = {}
    for flow, pairs in http_pairs(c):
        binds = [(k, v) for k, v in pairs if k.value == "bind"]
        if network == "loopback":
            for _, v in binds:
                if not is_loopback(v):
                    sys.exit(
                        f"{source}: http.bind '{getattr(v, 'value', '?')}' is not a loopback address, but "
                        f"machine-profile.yaml sets network: loopback. Change one of them"
                    )
            continue
        opened = [(k, v) for k, v in binds if is_loopback(v)]
        if not opened:
            continue
        for _, v in opened:
            edits[v.start_mark.index, v.end_mark.index] = "0.0.0.0"
        # Never an address the renderer opened with auth off.
        auth = [v for k, v in pairs if k.value == "auth_enabled"]
        insecure = [v for k, v in pairs if k.value == "allow_insecure_bind"]
        for v in auth:
            if scalar(v) not in YAML_TRUE:
                edits[v.start_mark.index, v.end_mark.index] = "true"
                changed.add(f"{source}: http.auth_enabled set to true")
        for v in insecure:
            if scalar(v) not in YAML_FALSE:
                edits[v.start_mark.index, v.end_mark.index] = "false"
                changed.add(f"{source}: http.allow_insecure_bind set to false")
        if not auth:
            at = opened[0][0].start_mark
            edits[at.index, at.index] = "auth_enabled: true" + (", " if flow else "\n" + " " * at.column)
    if not edits:
        return c
    out_text = c
    for (start, end), new in sorted(edits.items(), reverse=True):
        out_text = out_text[:start] + new + out_text[end:]
    # An anchor, an alias or an unusual key can make an edit miss: check what
    # the result says rather than trust it.
    try:
        ok = all(
            not any(is_loopback(v) for k, v in pairs if k.value == "bind")
            and [k for k, _ in pairs if k.value == "auth_enabled"] != []
            and all(scalar(v) in YAML_TRUE for k, v in pairs if k.value == "auth_enabled")
            for _, pairs in http_pairs(out_text)
            if any(k.value == "bind" for k, _ in pairs)
        )
    except yaml.YAMLError:
        ok = False
    if not ok:
        sys.exit(
            f"{source}: cannot open http.bind to the network as written. Write http.bind and "
            f"http.auth_enabled as plain values in the http block, or set network: loopback in "
            f"machine-profile.yaml to keep it on this machine"
        )
    return out_text


def render(c, source, runtime=True):
    # Every file rendered is checked, before the rewrites and again after them
    # (below): what ships is the text after, and that is what the runtime reads.
    check_token(c, source)
    c = pcmd.sub(lambda m: f"{prefix}/bin/anolis-provider-{m.group(2)}", c)

    # #694: the project installs under projects/<profile>/, the directory's
    # name, whatever project name the path was written with: a project copied
    # under a new name keeps its old name in its paths. Only this project's
    # files are installed, so a path must name one of them.
    def project_path(m):
        rel = f"{m.group(2)}/{m.group(3)}"
        if in_comment(m.string, m.start()):
            return f"{prefix}/projects/{profile}/{rel}"
        if rel not in shipped:
            sys.exit(
                f"{source}: '{m.group(0)}' names {rel}, which is not a file this bundle "
                f"ships from {pd}"
            )
        if m.group(1) != profile:
            renamed.add(m.group(1))
        return f"{prefix}/projects/{profile}/{rel}"

    c = ppath.sub(project_path, c)
    if runtime:  # an http block in a provider's config is the provider's
        c = render_bind(c, source)
    check_token(c, source)
    check_token_text(c, source)
    return c


renamed = set()
changed = set()
(out / "config").mkdir(parents=True, exist_ok=True)
pcfg = out / "projects" / profile / "config"
pcfg.mkdir(parents=True, exist_ok=True)
if behs:
    bo = out / "projects" / profile / "behaviors"
    bo.mkdir(parents=True, exist_ok=True)
    for f in behs:
        check_token_text(f.read_bytes().decode("latin-1"), f.name)
        shutil.copy2(f, bo / f.name)
# Load the machine-profile once: pinned providers (#226 cross-validation) and
# the runtime_profiles map (inert-default baking below).
mp_src = pd / "machine-profile.yaml"
if not mp_src.exists():
    sys.exit(f"machine profile not found: {mp_src}")
# It ships verbatim, beside the project's configs.
mp_text = read(mp_src)
check_token(mp_text, mp_src.name)
check_token_text(mp_text, mp_src.name)
mp_data = yaml.safe_load(mp_text) or {}
# PyYAML keeps the last of a duplicate key, which could open a project whose
# author reads the first.
if len(keyed(yaml.compose(mp_text), "network")) > 1:
    sys.exit(f"{mp_src.name}: sets network more than once; keep one")
network = mp_data.get("network", "lan")
if network not in ("lan", "loopback"):
    sys.exit(f"{mp_src.name}: network is '{network}'; it must be lan or loopback")
# The entries as nodes, for the text of each key: PyYAML loads `on:` as True.
# It also keeps the last of a duplicate key, where the install reads the first.
maps = keyed(yaml.compose(mp_text), "runtime_profiles")
if len(maps) > 1:
    sys.exit(f"{mp_src.name}: sets runtime_profiles more than once; keep one")
if not maps or not isinstance(maps[0], yaml.MappingNode) or not maps[0].value:
    sys.exit(f"machine profile has no runtime_profiles map: {mp_src}")
own = [k.value for k, _ in maps[0].value if isinstance(k, yaml.ScalarNode)]
for variant in own:
    if own.count(variant) > 1:
        sys.exit(f"{mp_src.name}: sets runtime_profiles.{variant} more than once; keep one")
profile_map = {k.value: v for k, v in merged(maps[0])}
profile_map.update({k.value: v for k, v in maps[0].value if k.value in own and k.value != "<<"})
profile_map = {k: v.value if v.tag == "tag:yaml.org,2002:str" else None for k, v in profile_map.items()}
if not profile_map.get("manual"):
    sys.exit(f"runtime_profiles has no inert 'manual' variant: {mp_src}")
# The runtime configs: every anolis-runtime.*.yaml, and every file the profile
# names, whatever it is called (#1047). The install looks a variant up as
# config/<file name>, whatever directory the profile gives, so that is the file
# taken here.
rts = set(cfg.glob("anolis-runtime.*.yaml"))
for variant, rel in profile_map.items():
    if not rel:
        sys.exit(f"{mp_src.name}: runtime_profiles.{variant} names no file")
    src = cfg / Path(rel).name
    if not src.is_file():
        sys.exit(
            f"{mp_src.name}: runtime_profiles.{variant} names '{rel}', but {src} is missing. The install "
            f"looks there: put the file at config/{src.name}, or correct or remove the entry"
        )
    try:
        differs = os.path.isfile(pd / rel) and not filecmp.cmp(pd / rel, src, shallow=False)
    except OSError as e:
        sys.exit(f"{mp_src.name}: cannot compare what runtime_profiles.{variant} names with config/{src.name}: {e}")
    if differs:
        sys.exit(
            f"{mp_src.name}: runtime_profiles.{variant} names '{rel}', but the install would use "
            f"config/{src.name}, which is different. Name config/{src.name}, or move the file there "
            f"under a name of its own"
        )
    rts.add(src)
rts = sorted(rts)
pcs = sorted(set(cfg.glob("provider-*.yaml")) - set(rts))
# What the bundle ships under projects/<profile>/, as project-relative paths.
shipped = {f"config/{f.name}" for f in rts + pcs} | {f"behaviors/{f.name}" for f in behs}
# For the shell, NUL-separated: a file name may hold anything else.
lists = Path(sys.argv[5])
(lists / "runtime-configs").write_bytes(b"".join(os.fsencode(f.name) + b"\0" for f in rts))
(lists / "variants").write_bytes(
    b"".join(os.fsencode(x) + b"\0" for k, rel in profile_map.items() for x in (k, Path(rel).name))
)
pinned = set((mp_data.get("components") or {}).get("providers") or {})
prov_cmd = re.compile(re.escape(prefix) + r"/bin/anolis-provider-([a-z0-9-]+)$")
referenced = set()
rendered = {}
for rc in rts:
    text = render(read(rc), rc.name)
    # #226: every provider command in the rendered config must resolve to a
    # pinned/bundled provider binary. A config naming an unpinned provider would
    # produce a bundle whose checksums pass but whose runtime crash-loops.
    try:
        doc = yaml.safe_load(text) or {}
    except Exception:  # a bad tag raises any of several, and the message can quote the file
        sys.exit(f"{rc.name}: not a runtime config: it holds a tag or a value that cannot be loaded")
    if not isinstance(doc, dict):
        sys.exit(f"{rc.name}: not a runtime config: it holds no top-level keys")
    provs = doc.get("providers") or []
    if not isinstance(provs, list) or not all(isinstance(prov, dict) for prov in provs):
        sys.exit(f"{rc.name}: not a runtime config: providers is not a list of mappings")
    for prov in provs:
        name = prov.get("id") or prov.get("name") or "?"
        cmd = str(prov.get("command") or "")
        m = prov_cmd.match(cmd)
        if not m or m.group(1) not in pinned:
            sys.exit(
                f"{rc.name}: provider '{name}' command '{cmd}' does not resolve to a pinned "
                f"provider binary (pinned: {', '.join(sorted(pinned)) or 'none'}) — add it to "
                f"components.providers in machine-profile.yaml or fix the config"
            )
        referenced.add(m.group(1))
    (pcfg / rc.name).write_text(text, encoding="utf-8")
    rendered[rc.name] = text
for extra in sorted(pinned - referenced):
    print(f"warning: pinned provider '{extra}' is referenced by no runtime config", file=sys.stderr)
# Bake the inert default (the reserved `manual` runtime_profiles key) as the
# bundle's config/runtime.yaml. The map is required (no filename guessing); the
# install step re-resolves --variant against this same map and verifies inert.
default_src = cfg / Path(profile_map["manual"]).name
default_text = rendered[default_src.name]
# Verify the baked default is inert at stage time too. The bundle's own
# install.sh is fetched from the pinned release and may predate the install-time
# gate, so this pyyaml check (a real parser, robust to true/yes/on/quoting) is
# the belt-and-suspenders that also protects the offline --local path.
_auto = (yaml.safe_load(default_text) or {}).get("automation") or {}
if _auto.get("enabled") or "mode_transition_hooks" in _auto:
    sys.exit(f"the 'manual' variant is not inert (automation enabled or hooks present): {default_src}")
(out / "config" / "runtime.yaml").write_text(default_text, encoding="utf-8")
# Provider configs ship once, under projects/, where the rendered runtime
# configs point. A config/providers/ copy was written and never read (#515).
for pc in pcs:
    (pcfg / pc.name).write_text(render(read(pc), pc.name, runtime=False), encoding="utf-8")
for name in sorted(renamed):
    print(f"note: paths naming project '{name}' point at projects/{profile}/, where it installs", file=sys.stderr)
for note in sorted(changed):
    print(f"note: {note}, because the bundle opens http.bind to the network", file=sys.stderr)
mp = pd / "machine-profile.yaml"
if mp.exists():
    shutil.copy2(mp, out / "projects" / profile / "machine-profile.yaml")
PY
    then
        die "config render failed"
    fi
    # What the install preflight would refuse is refused here, before a bundle
    # carries it to a machine (#531).
    local rendered refusal i found
    local -a runtime_configs variants
    mapfile -d '' -t runtime_configs < "${dl}/runtime-configs"
    mapfile -d '' -t variants < "${dl}/variants"
    for rendered in "${dest}/config/runtime.yaml" "${runtime_configs[@]/#/"${dest}/projects/${profile}/config/"}"; do
        if ! refusal=$(preflight_runtime_config "${rendered}" 2>&1); then
            printf '%s\n' "${refusal//"${dest}/"/}" >&2
            die "no bundle was made: the install would refuse ${rendered#"${dest}/"}"
        fi
    done
    # The install reads the profile without a YAML parser. Let it look up each
    # variant the parser found, and hold it to the same file.
    for ((i = 0; i < ${#variants[@]}; i += 2)); do
        found=$(RUNTIME_VARIANT="${variants[i]}" _resolve_variant_src "${dest}/projects/${profile}" >/dev/null 2>&1
            printf '%s' "${RESOLVED_VARIANT_SRC##*/}") || found=""
        if [[ "${found}" != "${variants[i + 1]}" ]]; then
            log_err "machine-profile.yaml: the install cannot read runtime_profiles.${variants[i]}, which names config/${variants[i + 1]}"
            log_info "Write it as a plain line under runtime_profiles:, two spaces in, with LF line ends:"
            log_info "    ${variants[i]}: config/${variants[i + 1]}"
            log_info "with no space or quote in the key or the path (rename a file that has one), and no anchor or alias."
            die "no bundle was made: the install could not select variant '${variants[i]}'"
        fi
    done

    emit_systemd_unit > "${dest}/systemd/anolis-runtime.service"

    # Manifest — generic over providers. Also records the stage-time prefix
    # (#222: --local refuses a differing --prefix) and the resolved
    # telemetry-export pin (#223: the offline --local path has no profile).
    if ! python3 - "${dest}/manifest.json" "${profile}" "${runtime_version}" "${arch}" "${p_names[*]-}" "${p_vers[*]-}" "${PREFIX}" "${ASSEMBLED_TELEMETRY_EXPORT_PIN}" <<'PY'
import json, sys
out, profile, version, arch, names, vers, prefix, tex_pin = sys.argv[1:9]
names, vers = names.split(), vers.split()
components = {
    "runtime": {"version": version},
    "providers": {n: {"version": v} for n, v in zip(names, vers)},
}
if tex_pin:
    components["optional"] = {"telemetry_export": {"version": tex_pin}}
json.dump(
    {
        "schema_version": 1,
        "profile": profile,
        "version": version,
        "arch": arch,
        "prefix": prefix,
        "components": components,
    },
    open(out, "w"),
    indent=2,
)
PY
    then
        die "manifest generation failed"
    fi

    cat > "${dest}/README.txt" <<EOF
Anolis Bundle: ${profile} v${runtime_version} (${arch})

Offline install:
    sudo ./install.sh --local <this-bundle>.tar.gz

Verify:
    anolis-runtime --version
    systemctl status anolis-runtime

See manifest.json for component versions.
EOF

    ( cd "${dest}" && find . -type f -not -name 'checksums.sha256' -print0 | LC_ALL=C sort -z \
        | xargs -0 sha256sum > checksums.sha256 )

    rm -rf "${dl}"
}

# Resolve a target architecture: explicit --arch, else the host.
resolve_target_arch() {
    local arch="${TARGET_ARCH:-}"
    if [[ -z "${arch}" ]]; then
        arch=$(uname -m)
        case "${arch}" in
            aarch64|arm64) arch="arm64" ;;
            x86_64)        arch="x86_64" ;;
            *) die "unsupported host arch '${arch}' — pass --arch arm64|x86_64" ;;
        esac
    else
        # Release assets are named linux-arm64 / linux-x86_64; accept the
        # uname -m spelling too (#407). stderr: callers use $(...).
        case "${arch}" in
            aarch64|arm64) arch="arm64" ;;
            x86_64)        arch="x86_64" ;;
            *) die "unsupported --arch '${arch}' (arm64|x86_64)" >&2 ;;
        esac
    fi
    printf '%s' "${arch}"
}

# Pack the directory $1 as the tarball $3, under the top-level name $2.
#
# The same project and pins give the same bytes on any machine, so the digest
# vouches for the contents, and nothing of the machine goes to the target (#928):
# entries in one order, owned by 0:0, with one time and fixed modes, whatever the
# project's clone and the temp dir gave them, and no time or name in the gzip
# header. The time is SOURCE_DATE_EPOCH when it is set, and 1980-01-01 UTC
# otherwise: tar warns about 1970.
_pack_bundle() {
    local dir="$1" name="$2" dest="$3" tmp="$3.tmp.$$"
    find "${dir}" -type f -exec chmod 644 {} +
    chmod 755 "${dir}"/bin/* "${dir}/install.sh"
    if ! env -u TAR_OPTIONS tar --create --directory="$(dirname "${dir}")" --format=gnu --sort=name \
        --owner=0 --group=0 --numeric-owner --mode='a-s,u=rwX,go=rX' --mtime="@${SOURCE_DATE_EPOCH:-315532800}" \
        --transform="flags=r;s|^$(basename "${dir}")|${name}|" "$(basename "${dir}")" \
        | env -u GZIP gzip -n > "${tmp}" || ! mv -f "${tmp}" "${dest}"; then
        rm -f "${tmp}"
        die "stage: could not write ${dest}"
    fi
}

# What packing needs, checked before anything is downloaded.
_check_pack_deps() {
    # Not a pipe into grep -q: that closes it early, and pipefail then reports
    # tar's SIGPIPE as a missing GNU tar.
    [[ "$(tar --version 2>/dev/null)" == *"GNU tar"* ]] \
        || die "--stage needs GNU tar, for a bundle that is the same wherever it is made; this machine's tar is another one"
    command -v gzip >/dev/null 2>&1 || die "--stage needs gzip"
    [[ "${SOURCE_DATE_EPOCH:-0}" =~ ^[0-9]{1,11}$ ]] \
        || die "SOURCE_DATE_EPOCH is '${SOURCE_DATE_EPOCH}'; it must be a whole number of seconds since 1970"
}

# --stage: build an offline bundle from a config and tar it (no install).
do_stage() {
    stage_check_deps
    _check_pack_deps
    local arch
    arch=$(resolve_target_arch)

    STAGE_TMP=$(mktemp -d)
    # Cleanup fires at script exit; STAGE_TMP is a global so it is still set then
    # (function-locals would be out of scope and unbound under `set -u`).
    trap 'rm -rf "${STAGE_TMP:-}"' EXIT
    local staging="${STAGE_TMP}/staging"

    assemble_bundle "${staging}" "${arch}"

    local bundle="anolis-${ASSEMBLED_PROFILE}-${ASSEMBLED_RUNTIME_VERSION}-${arch}"
    mkdir -p "${STAGE_DIR}"
    local abs_out
    abs_out=$(cd "${STAGE_DIR}" && pwd)
    _pack_bundle "${staging}" "${bundle}" "${abs_out}/${bundle}.tar.gz"
    # Standard `sha256sum` output — digest plus a *bare* filename — so the
    # air-gap operator's `sha256sum -c` works from whatever directory they
    # carried both files into (#268). Staging an absolute path here would name a
    # file that does not exist on the target machine.
    ( cd "${abs_out}" && sha256sum "${bundle}.tar.gz" > "${bundle}.tar.gz.sha256" )

    log_ok "stage: wrote ${bundle}.tar.gz and ${bundle}.tar.gz.sha256 to ${abs_out}"
    # Commands for the target, run from the directory the two files are carried
    # into: no staging path, and the bundle's own install.sh (#533).
    log_info "Carry both files to the target, then run there:"
    log_info "  sha256sum -c ${bundle}.tar.gz.sha256"
    log_info "  tar xzf ${bundle}.tar.gz"
    log_info "  sudo ${bundle}/install.sh --local ${bundle}.tar.gz"
}

# =============================================================================
# Main
# =============================================================================

main() {
    # Don't inherit a permissive caller umask — installed file/dir modes must
    # not depend on the invoking environment (#154).
    umask 022

    parse_args "$@"

    # Stage runs on another machine than the one the prefix names. Uninstall
    # also checks an existing prefix with the stricter _removable_prefix, and
    # refuses one its units do not run from (#544), but a prefix that does not
    # exist and that no unit names still gets only this check.
    if [[ -z "${STAGE_DIR}" ]]; then
        check_prefix "refusing --prefix '${PREFIX}'"
    fi

    # Stage mode: build an offline bundle from a local config. Dev-side — no
    # root, no install, no network beyond fetching release assets.
    if [[ -n "${STAGE_DIR}" ]]; then
        do_stage
        exit 0
    fi

    # Phase 1: root check
    phase_root_check

    # Handle uninstall early
    if [[ ${UNINSTALL} -eq 1 ]]; then
        if [[ ${DRY_RUN} -eq 1 ]]; then
            log_info "[dry-run] would uninstall from ${PREFIX}"
            exit 0
        fi
        do_uninstall
        exit 0
    fi

    # Handle rollback early
    if [[ ${ROLLBACK} -eq 1 ]]; then
        if [[ ${DRY_RUN} -eq 1 ]]; then
            log_info "[dry-run] would roll back the binaries and the saved manifest.json from ${PREFIX}/.prev"
            if _prev_is_one_version && [[ -d "${PREFIX}/.prev/state" ]]; then
                log_info "[dry-run] would restore the project and config/runtime.yaml too, and move aside what they replace"
            else
                log_warn "[dry-run] would leave projects/ and config/runtime.yaml as they are: this backup does not hold them for the same version"
            fi
            if [[ -f "${PREFIX}/.prev/anolis-runtime" ]] && _prev_is_one_version; then
                local added
                added=$(_binaries_not_in "${PREFIX}/.prev" | paste -sd ' ')
                [[ -z "${added}" ]] || log_info "[dry-run] would move out of ${PREFIX}/bin, since the restored version did not have them: ${added}"
            fi
            _print_rollback_target
            exit 0
        fi
        do_rollback
        exit 0
    fi

    echo ""
    echo "Anolis Provisioning"
    echo "━━━━━━━━━━━━━━━━━━━"
    echo ""

    if [[ ${DRY_RUN} -eq 1 ]]; then
        log_info "DRY RUN — no changes will be made"
        echo ""
        dry_run_phase "detect architecture"
        if [[ -n "${PROJECT_DIR}" ]]; then
            dry_run_phase "assemble bundle from config ${PROJECT_DIR} (online)"
        else
            dry_run_phase "use local bundle ${LOCAL_PATH:-<required: --project or --local>}"
        fi
        if [[ -z "${PROJECT_DIR}" && ( -d "${LOCAL_PATH}" || -f "${LOCAL_PATH}" ) ]]; then
            # Reading a local bundle changes nothing on the host. Adopt its
            # staged prefix and verify it as the install would, before the
            # version check runs its binary.
            BUNDLE_DIR="${LOCAL_PATH}"
            if [[ -f "${LOCAL_PATH}" ]]; then
                BUNDLE_DIR=$(mktemp -d)
                trap 'rm -rf "${BUNDLE_DIR}"' EXIT
                tar -xzf "${LOCAL_PATH}" -C "${BUNDLE_DIR}" --strip-components=1
            fi
            if [[ -f "${BUNDLE_DIR}/manifest.json" ]]; then
                _adopt_bundle_prefix
            fi
            phase_verify
            phase_version_check
        else
            dry_run_phase "verify checksums"
            dry_run_phase "compare the bundle's runtime version with the installed one (refuse an older one without --allow-downgrade)"
        fi
        dry_run_phase "create system user ${ANOLIS_USER}"
        dry_run_phase "create directories at ${PREFIX}"
        dry_run_phase "backup existing binaries"
        dry_run_phase "install binaries to ${PREFIX}/bin/"
        dry_run_phase "install project config"
        if [[ ${REPLACE_CONFIG} -eq 1 ]]; then
            dry_run_phase "replace the runtime config with variant '${RUNTIME_VARIANT:-manual}' (verify inert; an existing ${PREFIX}/config/runtime.yaml moves to runtime.yaml.replaced-<UTC time>)"
        else
            dry_run_phase "install runtime config, variant '${RUNTIME_VARIANT:-manual}' (verify inert; skip if exists)"
        fi
        dry_run_phase "generate runtime API token at ${RUNTIME_ENV_FILE} (reuse if exists)"
        dry_run_phase "host preflight: run each binary, the runtime's --check-config and each provider's --check-host as ${ANOLIS_USER}"
        dry_run_phase "write manifest.json"
        dry_run_phase "install systemd units"
        [[ ${WITH_TELEMETRY_EXPORT} -eq 1 ]] && dry_run_phase "provision telemetry-export service (venv + config + unit; inert until secrets)"
        [[ ${WITH_OBSERVABILITY} -eq 1 ]] && dry_run_phase "provision observability stack (influxdb2 + grafana via vendor apt; retention ${OBSERVABILITY_RETENTION}; scoped tokens; services start regardless of --no-start)"
        if [[ ${KEEP_HOSTNAME} -eq 1 ]]; then
            dry_run_phase "keep hostname $(hostname) (--keep-hostname)"
        else
            dry_run_phase "set hostname"
        fi
        [[ ${NO_START} -eq 0 ]] && dry_run_phase "start services"
        [[ ${NO_START} -eq 0 ]] && dry_run_phase "health check"
        echo ""
        exit 0
    fi

    # Execute phases
    phase_detect
    phase_prepare_bundle
    phase_verify
    preflight_variant_selection
    phase_version_check
    _install_txn_refuse_stale
    phase_system_user
    phase_directories
    _install_txn_begin
    phase_backup
    phase_install_binaries
    phase_config_project
    phase_config_runtime
    phase_runtime_auth
    phase_host_preflight
    _install_txn_commit
    phase_manifest
    phase_systemd
    phase_telemetry_export
    phase_observability
    if [[ ${KEEP_HOSTNAME} -eq 1 ]]; then
        log_skip "hostname: keeping $(hostname) (--keep-hostname)"
    else
        phase_hostname
    fi
    phase_start
    phase_health
    phase_summary

    if _install_failed; then
        exit 1
    fi
}

# Run main() in every real invocation — direct (`bash install.sh`), piped
# (`curl ... | bash -s --`), and `bash -c`. A BASH_SOURCE==$0 guard cannot be
# used here: the primary install path pipes the script to `bash -s`, where
# BASH_SOURCE is empty (and would trip `set -u`). Unit tests that source this
# file for function-level testing set ANOLIS_INSTALL_SH_NO_MAIN=1 to skip main.
if [[ -z "${ANOLIS_INSTALL_SH_NO_MAIN:-}" ]]; then
    main "$@"
fi
