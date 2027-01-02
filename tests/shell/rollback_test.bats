#!/usr/bin/env bats
# Tests for install.sh --rollback (restore .prev binaries).
# Run without root, network, or systemd: --prefix points at a temp dir and
# there is no systemd unit, so the restart branch degrades to a warning.

INSTALL_SH="${BATS_TEST_DIRNAME}/../../tools/install.sh"
RUN_AS_ROOT="${BATS_TEST_DIRNAME}/helpers/run_as_root.sh"

setup() {
    PREFIX_DIR=$(mktemp -d)
}

teardown() {
    rm -rf "${PREFIX_DIR}"
}

@test "--help documents --rollback" {
    run bash "${INSTALL_SH}" --help
    [ "$status" -eq 0 ]
    [[ "${output}" == *"--rollback"* ]]
}

@test "--rollback without root fails" {
    if [ "$EUID" -eq 0 ]; then
        skip "running as root"
    fi
    run bash "${INSTALL_SH}" --rollback --prefix "${PREFIX_DIR}"
    [ "$status" -ne 0 ]
    [[ "${output}" == *"must be run as root"* ]]
}

@test "--rollback fails clearly when there is no .prev backup" {
    run bash "${RUN_AS_ROOT}" "${INSTALL_SH}" --rollback --prefix "${PREFIX_DIR}"
    [ "$status" -ne 0 ]
    [[ "${output}" == *"nothing to roll back"* ]]
    [[ "${output}" == *".prev/anolis-runtime not found"* ]]
}

@test "--rollback restores binaries from .prev" {
    mkdir -p "${PREFIX_DIR}/bin" "${PREFIX_DIR}/.prev"
    printf 'new-runtime' > "${PREFIX_DIR}/bin/anolis-runtime"
    printf 'new-provider' > "${PREFIX_DIR}/bin/anolis-provider-foo"
    printf 'old-runtime' > "${PREFIX_DIR}/.prev/anolis-runtime"
    printf 'old-provider' > "${PREFIX_DIR}/.prev/anolis-provider-foo"

    run bash "${RUN_AS_ROOT}" "${INSTALL_SH}" --rollback --prefix "${PREFIX_DIR}"
    [ "$status" -eq 0 ]
    [[ "${output}" == *"restored binaries from .prev/"* ]]
    [[ "${output}" == *"rollback complete"* ]]

    [ "$(cat "${PREFIX_DIR}/bin/anolis-runtime")" = "old-runtime" ]
    [ "$(cat "${PREFIX_DIR}/bin/anolis-provider-foo")" = "old-provider" ]
    [ -x "${PREFIX_DIR}/bin/anolis-runtime" ]
}

@test "--rollback warns when no systemd unit exists (no restart attempted)" {
    mkdir -p "${PREFIX_DIR}/bin" "${PREFIX_DIR}/.prev"
    printf 'old-runtime' > "${PREFIX_DIR}/.prev/anolis-runtime"

    run bash "${RUN_AS_ROOT}" "${INSTALL_SH}" --rollback --prefix "${PREFIX_DIR}"
    [ "$status" -eq 0 ]
    [[ "${output}" == *"restart the runtime manually"* ]]
}

@test "--dry-run --rollback prints intent and changes nothing" {
    mkdir -p "${PREFIX_DIR}/bin" "${PREFIX_DIR}/.prev"
    printf 'new-runtime' > "${PREFIX_DIR}/bin/anolis-runtime"
    printf 'old-runtime' > "${PREFIX_DIR}/.prev/anolis-runtime"

    run bash "${RUN_AS_ROOT}" "${INSTALL_SH}" --dry-run --rollback --prefix "${PREFIX_DIR}"
    [ "$status" -eq 0 ]
    [[ "${output}" == *"would roll back"* ]]
    [ "$(cat "${PREFIX_DIR}/bin/anolis-runtime")" = "new-runtime" ]
}

# ===========================================================================
# Naming the rollback target from the metadata phase_backup records (#315)
# ===========================================================================

_setup_prev_with_meta() {
    mkdir -p "${PREFIX_DIR}/bin" "${PREFIX_DIR}/.prev/meta"
    printf 'new-runtime' > "${PREFIX_DIR}/bin/anolis-runtime"
    printf 'old-runtime' > "${PREFIX_DIR}/.prev/anolis-runtime"
    printf 'anolis-runtime 0.1.39\n' > "${PREFIX_DIR}/.prev/meta/runtime-version"
    printf '{}\n' > "${PREFIX_DIR}/.prev/meta/manifest.json"
}

@test "--rollback names the version before restoring it (#315)" {
    _setup_prev_with_meta

    run bash "${RUN_AS_ROOT}" "${INSTALL_SH}" --rollback --prefix "${PREFIX_DIR}"
    [ "$status" -eq 0 ]
    [[ "${output}" == *"rollback target: anolis-runtime 0.1.39"* ]]
    [[ "${output}" == *"${PREFIX_DIR}/.prev/meta/manifest.json"* ]]
    # Named BEFORE the restore, not after.
    [[ "${output}" == *"rollback target: anolis-runtime 0.1.39"*"restored binaries from .prev/"* ]]
    [ "$(cat "${PREFIX_DIR}/bin/anolis-runtime")" = "old-runtime" ]
    # The metadata is not a binary: it must not be restored into bin/.
    [ ! -e "${PREFIX_DIR}/bin/meta" ]
    [ ! -e "${PREFIX_DIR}/bin/runtime-version" ]
}

@test "--dry-run --rollback names the version and restores nothing (#315)" {
    _setup_prev_with_meta

    run bash "${RUN_AS_ROOT}" "${INSTALL_SH}" --dry-run --rollback --prefix "${PREFIX_DIR}"
    [ "$status" -eq 0 ]
    [[ "${output}" == *"rollback target: anolis-runtime 0.1.39"* ]]
    [[ "${output}" == *"would roll back"* ]]
    [ "$(cat "${PREFIX_DIR}/bin/anolis-runtime")" = "new-runtime" ]
}

@test "--rollback of a backup without metadata says the version is unknown (#315)" {
    mkdir -p "${PREFIX_DIR}/bin" "${PREFIX_DIR}/.prev"
    printf 'old-runtime' > "${PREFIX_DIR}/.prev/anolis-runtime"

    run bash "${RUN_AS_ROOT}" "${INSTALL_SH}" --rollback --prefix "${PREFIX_DIR}"
    [ "$status" -eq 0 ]
    [[ "${output}" == *"rollback target: version unknown"* ]]
    [ "$(cat "${PREFIX_DIR}/bin/anolis-runtime")" = "old-runtime" ]
}

# ===========================================================================
# phase_backup: same-version re-run must not clobber the rollback point (#184)
# ===========================================================================

_setup_backup_dirs() {
    export ANOLIS_INSTALL_SH_NO_MAIN=1
    source "${INSTALL_SH}"
    set +u  # errexit+pipefail stay on so a non-final assertion fails the test (anolishq/anolis#207)

    PREFIX="${BATS_TEST_TMPDIR}/prefix"
    BUNDLE_DIR="${BATS_TEST_TMPDIR}/bundle"
    mkdir -p "${PREFIX}/bin" "${PREFIX}/.prev" "${BUNDLE_DIR}/bin"

    # Installed: v2 binaries. .prev: the v1 binaries from the last upgrade —
    # the rollback point that must survive a same-version re-run.
    printf 'runtime-v2\n' > "${PREFIX}/bin/anolis-runtime"
    printf 'bread-v2\n'   > "${PREFIX}/bin/anolis-provider-bread"
    printf 'runtime-v1\n' > "${PREFIX}/.prev/anolis-runtime"
    printf 'bread-v1\n'   > "${PREFIX}/.prev/anolis-provider-bread"
}

@test "phase_backup: identical incoming payload preserves .prev (#184)" {
    _setup_backup_dirs
    # Incoming bundle == installed binaries (idempotent re-run).
    cp "${PREFIX}/bin/anolis-runtime" "${BUNDLE_DIR}/bin/anolis-runtime"
    cp "${PREFIX}/bin/anolis-provider-bread" "${BUNDLE_DIR}/bin/anolis-provider-bread"

    run phase_backup
    [ "$status" -eq 0 ]
    [[ "${output}" == *".prev preserved"* ]]
    # The v1 rollback point is untouched.
    [ "$(cat "${PREFIX}/.prev/anolis-runtime")" = "runtime-v1" ]
    [ "$(cat "${PREFIX}/.prev/anolis-provider-bread")" = "bread-v1" ]
}

@test "phase_backup: differing incoming payload still snapshots to .prev" {
    _setup_backup_dirs
    # Incoming bundle carries a new version.
    printf 'runtime-v3\n' > "${BUNDLE_DIR}/bin/anolis-runtime"
    printf 'bread-v3\n'   > "${BUNDLE_DIR}/bin/anolis-provider-bread"

    run phase_backup
    [ "$status" -eq 0 ]
    [[ "${output}" == *"saved to .prev"* ]]
    # .prev now holds the currently-installed (v2) binaries.
    [ "$(cat "${PREFIX}/.prev/anolis-runtime")" = "runtime-v2" ]
}

@test "phase_backup: new binary in the bundle forces a snapshot" {
    _setup_backup_dirs
    # Same payload for existing files, plus one binary not installed yet.
    cp "${PREFIX}/bin/anolis-runtime" "${BUNDLE_DIR}/bin/anolis-runtime"
    cp "${PREFIX}/bin/anolis-provider-bread" "${BUNDLE_DIR}/bin/anolis-provider-bread"
    printf 'ezo-v1\n' > "${BUNDLE_DIR}/bin/anolis-provider-ezo"

    run phase_backup
    [ "$status" -eq 0 ]
    [[ "${output}" == *"saved to .prev"* ]]
}

# ---------------------------------------------------------------------------
# #543: .prev is a snapshot of bin/, and neither keeps a binary that the version
# it holds did not ship.
# ---------------------------------------------------------------------------

# Install a bundle whose bin/ holds the named files, each with content <name>@<tag>.
_install_bundle() {
    local tag="$1" name; shift
    rm -rf "${BUNDLE_DIR}/bin"; mkdir -p "${BUNDLE_DIR}/bin"
    for name in "$@"; do printf '%s@%s\n' "${name}" "${tag}" > "${BUNDLE_DIR}/bin/${name}"; done
    phase_backup
    phase_install_binaries
}

_names() { (cd "$1" && find . -maxdepth 1 -type f -printf '%f\n' | LC_ALL=C sort | tr '\n' ' '); }

_setup_543() {
    _setup_backup_dirs
    rm -rf "${PREFIX}"; mkdir -p "${PREFIX}/bin" "${PREFIX}/.prev" "${PREFIX}/config"
    chown() { :; }
    # No systemctl, so a rollback here never restarts a service of this machine's.
    command() { [[ "$1 $2" == "-v systemctl" ]] && return 1; builtin command "$@"; }
    REPLACE_CONFIG=0
    _install_bundle v1 anolis-runtime anolis-provider-x
}

@test "543: a backup holds what bin/ held, not what earlier backups left" {
    _setup_543
    _install_bundle v2 anolis-runtime
    rm "${PREFIX}/bin/anolis-provider-x"  # cleaned up by hand, as in the issue
    _install_bundle v3 anolis-runtime
    [ "$(_names "${PREFIX}/.prev")" = "anolis-runtime " ]
    run do_rollback
    [ "$status" -eq 0 ]
    [ "$(_names "${PREFIX}/bin")" = "anolis-runtime " ]
    [ "$(cat "${PREFIX}/bin/anolis-runtime")" = "anolis-runtime@v2" ]
}

@test "543: an install names a binary its bundle no longer ships, and leaves it" {
    _setup_543
    run _install_bundle v2 anolis-runtime
    [ "$status" -eq 0 ]
    [[ "${output}" == *"does not ship them: anolis-provider-x."* ]]
    [ "$(_names "${PREFIX}/bin")" = "anolis-provider-x anolis-runtime " ]
    # It is not a change by itself: the same bundle again keeps the rollback point (#184).
    run _install_bundle v2 anolis-runtime
    [[ "${output}" == *".prev preserved"* ]]
    [ "$(cat "${PREFIX}/.prev/anolis-runtime")" = "anolis-runtime@v1" ]
}

@test "543: a rollback moves aside a binary the newer version added" {
    _setup_543
    _install_bundle v2 anolis-runtime anolis-provider-x anolis-provider-y
    run do_rollback
    [ "$status" -eq 0 ]
    [ "$(_names "${PREFIX}/bin")" = "anolis-provider-x anolis-runtime " ]
    [ "$(cat "${PREFIX}/.prev/meta/removed/anolis-provider-y")" = "anolis-provider-y@v2" ]
    [[ "${output}" != *"several versions"* ]]
    [[ "${output}" == *"moved anolis-provider-y"* ]]
    [[ "${output}" != *"names anolis-provider-y"* ]]
    # What was set aside stays, through installs and a second rollback.
    _install_bundle v3 anolis-runtime anolis-provider-x anolis-provider-y
    [ "$(cat "${PREFIX}/.prev/meta/removed/anolis-provider-y")" = "anolis-provider-y@v2" ]
    run do_rollback
    [ "$(cat "${PREFIX}"/.prev/meta/removed/anolis-provider-y* | sort | tr '\n' ' ')" = "anolis-provider-y@v2 anolis-provider-y@v3 " ]
}

@test "543: --dry-run --rollback names what it would move, and moves nothing" {
    _setup_543
    _install_bundle v2 anolis-runtime anolis-provider-x anolis-provider-y
    run bash "${RUN_AS_ROOT}" "${INSTALL_SH}" --dry-run --rollback --prefix "${PREFIX}"
    [ "$status" -eq 0 ]
    [[ "${output}" == *"would move out of"*"anolis-provider-y"* ]]
    [ -f "${PREFIX}/bin/anolis-provider-y" ]
}

@test "543: a binary that cannot be moved stays, and the rollback goes on" {
    _setup_543
    _install_bundle v2 anolis-runtime anolis-provider-x anolis-provider-y
    mv() { [[ "$*" == *--backup* ]] && return 1; builtin command mv "$@"; }
    run do_rollback
    unset -f mv
    [ "$status" -eq 0 ]
    [[ "${output}" == *"could not move anolis-provider-y"* ]]
    [[ "${output}" == *"rollback complete"* ]]
    [ -f "${PREFIX}/bin/anolis-provider-y" ]
}

@test "543: a rollback warns when runtime.yaml names a provider it moved, in any form" {
    _setup_543
    _install_bundle v2 anolis-runtime anolis-provider-x anolis-provider-y
    local warned="names anolis-provider-y" form
    for form in "    command: ${PREFIX}/bin/anolis-provider-y" "  - {id: y0, command: '${PREFIX}/bin/anolis-provider-y'}" "    command: bin/anolis-provider-y --flag"; do
        printf 'providers:\n  - args: [a]\n%s\n' "${form}" > "${PREFIX}/config/runtime.yaml"
        : > "${PREFIX}/bin/anolis-provider-y"
        run do_rollback
        [[ "${output}" == *"${warned}"* ]]
    done
    printf 'providers:\n  - id: y0\n    command: bin/anolis-provider-y-two\n' > "${PREFIX}/config/runtime.yaml"
    : > "${PREFIX}/bin/anolis-provider-y"
    run do_rollback
    [[ "${output}" == *"moved anolis-provider-y"* ]]
    [[ "${output}" != *"${warned}"* ]]
}

@test "543: a file no bundle ships is backed up, and never moved" {
    _setup_543
    _install_bundle v2 anolis-runtime anolis-provider-x
    for f in notes.sh anolis-provider-x.bak-0.7.2 "anolis-provider-x " anolis-runtime.old; do printf 'mine\n' > "${PREFIX}/bin/${f}"; done
    run do_rollback
    [ "$status" -eq 0 ]
    for f in notes.sh anolis-provider-x.bak-0.7.2 "anolis-provider-x " anolis-runtime.old; do [ "$(cat "${PREFIX}/bin/${f}")" = mine ]; done
    [ "$(cat "${PREFIX}/bin/anolis-provider-x")" = "anolis-provider-x@v1" ]
    _install_bundle v3 anolis-runtime
    [ "$(cat "${PREFIX}/.prev/anolis-provider-x.bak-0.7.2")" = mine ]
}

@test "543: a symlink and a file named meta in bin/ do not upset the backup or the rollback" {
    _setup_543
    _install_bundle v2 anolis-runtime anolis-provider-x
    ln -s anolis-provider-x "${PREFIX}/bin/anolis-provider-link"
    printf 'mine\n' > "${PREFIX}/bin/meta"
    run do_rollback
    [ "$status" -eq 0 ]
    [ -L "${PREFIX}/bin/anolis-provider-link" ]
    run _install_bundle v3 anolis-runtime
    [ "$status" -eq 0 ]
    [ -d "${PREFIX}/.prev/meta" ]
    [ ! -e "${PREFIX}/.prev/.incoming" ]
    _prev_is_one_version
}

@test "543: a rollback moves nothing on the word of a backup that is not one version" {
    _setup_543
    _install_bundle v2 anolis-runtime anolis-provider-x anolis-provider-y
    command cp -r "${PREFIX}/.prev" "${BATS_TEST_TMPDIR}/whole"
    local change
    # No record; a file an older install.sh added; one it replaced; one missing.
    for change in 'rm meta/files' ': > anolis-provider-old' 'echo v9 > anolis-runtime' 'rm anolis-provider-x'; do
        rm -rf "${PREFIX}/.prev"; command cp -r "${BATS_TEST_TMPDIR}/whole" "${PREFIX}/.prev"
        : > "${PREFIX}/bin/anolis-provider-y"
        ( cd "${PREFIX}/.prev" && eval "${change}" )
        run do_rollback
        [ "$status" -eq 0 ]
        [[ "${output}" == *"left anolis-provider-y"* ]]
        [ -f "${PREFIX}/bin/anolis-provider-y" ]
    done
    # Said also when there is nothing in bin/ to leave, and by the dry run.
    rm -f "${PREFIX}"/bin/anolis-provider-*
    run do_rollback
    [[ "${output}" == *"may hold binaries of several versions"* ]]
    run bash "${RUN_AS_ROOT}" "${INSTALL_SH}" --dry-run --rollback --prefix "${PREFIX}"
    [[ "${output}" == *"may hold binaries of several versions"* ]]
}

@test "543: a backup stopped while its files are swapped names no version" {
    _setup_543
    printf '#!/bin/sh\necho "anolis-runtime 0.1.1"\n' > "${PREFIX}/bin/anolis-runtime"; chmod +x "${PREFIX}/bin/anolis-runtime"
    _install_bundle v2 anolis-runtime anolis-provider-x
    [ "$(cat "${PREFIX}/.prev/meta/runtime-version")" = "anolis-runtime 0.1.1" ]
    printf 'v3\n' > "${BUNDLE_DIR}/bin/anolis-runtime"
    rmdir() { exit 9; }  # right after the new files are in place
    run phase_backup
    unset -f rmdir
    [ "$status" -eq 9 ]
    [ ! -e "${PREFIX}/.prev/meta/runtime-version" ]
    ! _prev_is_one_version
}

@test "543: a directory in bin/ does not stop the backup" {
    _setup_543
    mkdir "${PREFIX}/bin/old" "${PREFIX}/.prev/.incoming"  # and a kill left this one
    : > "${PREFIX}/.prev/.incoming/anolis-provider-left"
    run _install_bundle v2 anolis-runtime anolis-provider-x
    [ "$status" -eq 0 ]
    [[ "${output}" == *"saved to .prev"* ]]
    [ "$(_names "${PREFIX}/.prev")" = "anolis-provider-x anolis-runtime " ]
    [ "$(cat "${PREFIX}/.prev/anolis-runtime")" = "anolis-runtime@v1" ]
}

@test "543: a backup that cannot be copied leaves the earlier one whole, and bin/ too" {
    _setup_543
    _install_bundle v2 anolis-runtime anolis-provider-x
    rm -rf "${BUNDLE_DIR}/bin"; mkdir -p "${BUNDLE_DIR}/bin"; printf 'v3\n' > "${BUNDLE_DIR}/bin/anolis-runtime"
    # The second file fails, so the first is already copied.
    cp() { [[ "$*" == *anolis-runtime* ]] && return 1; builtin command cp "$@"; }
    run phase_backup
    unset -f cp
    [ "$status" -eq 0 ]
    [[ "${output}" == *"failed to copy"* ]]
    [ "$(_names "${PREFIX}/.prev")" = "anolis-provider-x anolis-runtime " ]
    [ "$(cat "${PREFIX}/.prev/anolis-runtime")" = "anolis-runtime@v1" ]
    [ ! -e "${PREFIX}/.prev/.incoming" ]
    phase_install_binaries
    [ -f "${PREFIX}/bin/anolis-provider-x" ]
}

# ---------------------------------------------------------------------------
# #225: a rollback restores the project and runtime.yaml with the binaries.
# ---------------------------------------------------------------------------

# Install a bundle of project `rig`: _install_rig <bin tag> <project tag>. Runs
# the phases that change the prefix, as main does.
_install_rig() {
    local bin="$1" tag="$2" d="${BUNDLE_DIR}/projects/rig"
    rm -rf "${BUNDLE_DIR}"; mkdir -p "${BUNDLE_DIR}/bin" "${d}/config" "${d}/behaviors"
    printf 'runtime@%s\n' "${bin}" > "${BUNDLE_DIR}/bin/anolis-runtime"
    printf 'runtime_profiles:\n  manual: config/anolis-runtime.manual.yaml\n' > "${d}/machine-profile.yaml"
    printf 'runtime:\n  name: rig\n# %s\nhttp:\n  bind: 127.0.0.1\n' "${tag}" > "${d}/config/anolis-runtime.manual.yaml"
    printf 'provider %s\n' "${tag}" > "${d}/config/provider-x.yaml"
    printf '<tree %s/>\n' "${tag}" > "${d}/behaviors/main.xml"
    phase_backup
    phase_install_binaries
    phase_config_project
    phase_config_runtime
}

_setup_225() {
    _setup_543
    mkdir -p "${PREFIX}/projects" "${PREFIX}/anolis-data/runs"
    rm -f "${PREFIX}"/bin/* "${PREFIX}"/.prev/*
    printf 'run 1\n' > "${PREFIX}/anolis-data/runs/1"
    _install_rig v1 p1
}

# _is <bin tag> <project tag> <runtime.yaml tag>: what the prefix holds.
_is() {
    [ "$(cat "${PREFIX}/bin/anolis-runtime")" = "runtime@$1" ]
    [ "$(cat "${PREFIX}/projects/rig/config/provider-x.yaml")" = "provider $2" ]
    [ "$(cat "${PREFIX}/projects/rig/behaviors/main.xml")" = "<tree $2/>" ]
    grep -qxF "# $3" "${PREFIX}/config/runtime.yaml"
}

@test "225: a rollback after an upgrade restores binaries, project and runtime.yaml together" {
    _setup_225
    REPLACE_CONFIG=1
    _install_rig v2 p2
    _is v2 p2 p2
    printf 'run 2\n' > "${PREFIX}/anolis-data/runs/2"
    printf '# edited since\n' >> "${PREFIX}/config/runtime.yaml"
    run do_rollback
    [ "$status" -eq 0 ]
    _is v1 p1 p1
    # The config it replaced is set aside, edits included, and data is not touched.
    grep -qxF '# edited since' "${PREFIX}"/config/runtime.yaml.replaced-*
    [ "$(cat "${PREFIX}/anolis-data/runs/2")" = "run 2" ]
    [[ "${output}" == *"projects/"*"runtime.yaml"* ]]
}

@test "225: a kept runtime.yaml that did not change is not set aside" {
    _setup_225
    _install_rig v2 p2
    _is v2 p2 p1
    run do_rollback
    [ "$status" -eq 0 ]
    _is v1 p1 p1
    [ -z "$(ls "${PREFIX}"/config/runtime.yaml.replaced-* 2>/dev/null)" ]
}

@test "225: an install that changes only the project, or only the config, can be rolled back" {
    _setup_225
    _install_rig v1 p2
    _is v1 p2 p1
    run do_rollback
    _is v1 p1 p1

    _install_rig v1 p1
    printf '# mine\n' >> "${PREFIX}/config/runtime.yaml"
    REPLACE_CONFIG=1
    _install_rig v1 p1
    ! grep -qxF '# mine' "${PREFIX}/config/runtime.yaml"
    REPLACE_STAMP=""
    run do_rollback
    grep -qxF '# mine' "${PREFIX}/config/runtime.yaml"
}

@test "225: an install that changes nothing keeps the rollback point, --replace-config too" {
    _setup_225
    _install_rig v2 p2
    run _install_rig v2 p2
    [[ "${output}" == *".prev preserved"* ]]
    REPLACE_CONFIG=1
    _install_rig v3 p3
    run _install_rig v3 p3
    [[ "${output}" == *".prev preserved"* ]]
    run do_rollback
    _is v2 p2 p1
}

@test "225: projects/ and runtime.yaml go back only with the binaries they were saved with" {
    _setup_225
    _install_rig v2 p2
    printf 'runtime@v9\n' > "${PREFIX}/.prev/anolis-runtime"  # an older install.sh wrote here since
    run do_rollback
    [ "$status" -eq 0 ]
    _is v9 p2 p1
    [[ "${output}" == *"binaries only"* ]]
    # Nor when the saved project itself was changed.
    _install_rig v3 p3
    printf 'x\n' >> "${PREFIX}/.prev/state/projects/rig/behaviors/main.xml"
    run do_rollback
    _is v9 p3 p1
}

@test "225: a rollback from a binary-only backup says what it did not restore" {
    _setup_225
    _install_rig v2 p2
    rm -rf "${PREFIX}/.prev/state"  # as an install.sh before #225 left it
    run do_rollback
    [ "$status" -eq 0 ]
    _is v1 p2 p1
    [[ "${output}" == *"binaries only"*"projects/"*"runtime.yaml"* ]]
}

@test "225: a rollback deletes nothing: other projects stay, and what it replaces is moved aside" {
    _setup_225
    mkdir -p "${PREFIX}/projects/mine"; printf 'before\n' > "${PREFIX}/projects/mine/notes"
    _install_rig v2 p2
    printf 'since\n' > "${PREFIX}/projects/mine/notes"
    printf 'cal: 1.02\n' >> "${PREFIX}/projects/rig/config/provider-x.yaml"
    run do_rollback
    [ "$status" -eq 0 ]
    _is v1 p1 p1
    [ "$(cat "${PREFIX}/projects/mine/notes")" = since ]
    grep -qx 'cal: 1.02' "${PREFIX}/.prev/meta/removed/projects/rig/config/provider-x.yaml"
    [[ "${output}" == *"moved the newer ${PREFIX}/projects/rig to"* ]]
    # Again, after another edit: the first one set aside stays.
    printf 'cal: 1.03\n' >> "${PREFIX}/projects/rig/config/provider-x.yaml"
    run do_rollback
    _is v1 p1 p1
    [ "$(cat "${PREFIX}"/.prev/meta/removed/projects/rig*/config/provider-x.yaml | grep -c '^cal: ')" -eq 2 ]
    [ ! -e "${PREFIX}/.rollback" ]
}

@test "225: an upgrade under a new project name leaves the old project, and so does its rollback" {
    _setup_225
    command mv "${PREFIX}/projects/rig" "${PREFIX}/projects/old-rig"
    _install_rig v2 p2
    run do_rollback
    [ "$status" -eq 0 ]
    [ "$(cat "${PREFIX}/projects/old-rig/behaviors/main.xml")" = "<tree p1/>" ]
    [ -d "${PREFIX}/projects/rig" ]
}

# _data_in <dir>: a data dir with a run in it, as _holds_runtime_data looks for.
_data_in() { mkdir -p "$1/estop" "$1/runs"; : > "$1/estop/x.json"; : > "$1/runs/x.json"; _holds_runtime_data "$1"; }

@test "225: a rollback keeps the data directory in use, however it is written" {
    _setup_225
    rm -rf "${PREFIX}/anolis-data"
    local other="${BATS_TEST_TMPDIR}/da'ta #2" c="${PREFIX}/config/runtime.yaml" line want
    _data_in "${other}"; _data_in "${PREFIX}/data3"; _data_in "${PREFIX}/config/anolis-data"
    for line in "  data_dir: \"${other}\"|${other}" "  data_dir: ../data3|${PREFIX}/data3" "|${PREFIX}/config/anolis-data"; do
        want="${line#*|}"; line="${line%%|*}"
        _install_rig v2 p2
        sed -i "s|^  data_dir: .*|${line}|" "${c}"
        run do_rollback
        [ "$status" -eq 0 ]
        _is v1 p1 p1
        [ "$(_yaml_block_value "${c}" runtime data_dir)" = "${want}" ]
        [[ "${output}" == *"keeping runtime.data_dir at ${want}"* ]]
    done
}

@test "225: a rollback uses the saved data directory when only that one holds data, and warns" {
    _setup_225
    _data_in "${PREFIX}/anolis-data"
    _install_rig v2 p2
    sed -i "s|^  data_dir: .*|  data_dir: /mnt/not-mounted|" "${PREFIX}/config/runtime.yaml"
    run do_rollback
    grep -qx "  data_dir: ${PREFIX}/anolis-data" "${PREFIX}/config/runtime.yaml"
    [[ "${output}" == *"/mnt/not-mounted"*"not mounted"* ]]
}

# _reads <config>: the directory a runtime from 0.2.0 on reads with it.
_reads() {
    python3 -c 'import os, sys, yaml
d = (yaml.safe_load(open(sys.argv[1])).get("runtime") or {}).get("data_dir") or "anolis-data"
print(os.path.normpath(os.path.join(os.path.dirname(sys.argv[2]), d)))' "$1" "${PREFIX}/config/runtime.yaml"
}

# The saved config can leave data_dir out, as a variant copied by hand does. A
# runtime then reads beside the config, wherever the data is.
@test "225: a rollback writes the data directory out when the saved config does not name it" {
    _setup_225
    local c="${PREFIX}/config/runtime.yaml" line
    rm -rf "${PREFIX}/anolis-data"
    for line in '' '  data_dir: ../anolis-data' '  data_dir: anolis-data'; do
        rm -rf "${PREFIX}/anolis-data" "${PREFIX}/config/anolis-data" "${PREFIX}/.prev"; mkdir "${PREFIX}/.prev"
        printf 'runtime:\n  name: rig\n%s\n# p1\n' "${line}" > "${c}"
        _install_rig "v2${#line}" p2
        printf 'runtime:\n  data_dir: %s/anolis-data\n' "${PREFIX}" > "${c}"
        _data_in "${PREFIX}/anolis-data"   # a stop is latched after the upgrade
        run do_rollback
        [ "$status" -eq 0 ]
        grep -qx '# p1' "${c}"
        [ "$(_reads "${c}")" = "${PREFIX}/anolis-data" ]
        [[ "${output}" != *"is not used"* ]]
        # The newer config's directory out of reach: the data that is there is named.
        sed -i 's|^  data_dir: .*|  data_dir: /mnt/not-mounted|' "${c}"
        run do_rollback
        [ "$(_reads "${c}")" = "${PREFIX}/anolis-data" ]
        [[ "${output}" == *"not mounted"* ]]
    done
}

@test "225: a one-line runtime block in the current config stops the rollback, unless the file is unchanged" {
    _setup_225
    local c="${PREFIX}/config/runtime.yaml"
    printf 'runtime: {name: rig, data_dir: %s/d9}\n# p1\n' "${PREFIX}" > "${c}"
    _install_rig v2 p2
    run do_rollback
    [ "$status" -eq 0 ]
    _is v1 p1 p1
    [[ "${output}" != *"data_dir"* ]]
    _install_rig v3 p3
    printf '# edited\n' >> "${c}"
    run do_rollback
    [ "$status" -ne 0 ]
    [[ "${output}" == *"one-line runtime block"*"Nothing was changed"* ]]
    _is v3 p3 p1
    [ ! -e "${PREFIX}/.rollback" ]
}

@test "225: a data directory with a backslash is kept" {
    _setup_225
    local odd="${BATS_TEST_TMPDIR}/a\\tb"
    rm -rf "${PREFIX}/anolis-data"; _data_in "${odd}"
    _install_rig v2 p2
    printf "runtime:\n  data_dir: '%s'\n" "${odd}" > "${PREFIX}/config/runtime.yaml"
    run do_rollback
    [ "$(_reads "${PREFIX}/config/runtime.yaml")" = "${odd}" ]
}

@test "225: a runtime.yaml that cannot be prepared stops the rollback before it changes anything" {
    _setup_225
    rm -rf "${PREFIX}/anolis-data"; _data_in "${PREFIX}/data3"
    _install_rig v2 p2
    sed -i "s|^  data_dir: .*|  data_dir: ${PREFIX}/data3|" "${PREFIX}/config/runtime.yaml"
    chmod() { [[ "$*" == *--reference* ]] && return 1; builtin command chmod "$@"; }
    run do_rollback
    unset -f chmod
    [ "$status" -ne 0 ]
    [[ "${output}" == *"Nothing was changed"* ]]
    [ ! -e "${PREFIX}/.rollback" ]
    _is v2 p2 p1
}

@test "225: a rollback names both data directories when both hold data" {
    _setup_225
    _data_in "${PREFIX}/anolis-data"; _data_in "${PREFIX}/data3"
    _install_rig v2 p2
    sed -i "s|^  data_dir: .*|  data_dir: ${PREFIX}/data3|" "${PREFIX}/config/runtime.yaml"
    run do_rollback
    grep -qx "  data_dir: ${PREFIX}/data3" "${PREFIX}/config/runtime.yaml"
    [[ "${output}" == *"keeping runtime.data_dir at ${PREFIX}/data3; ${PREFIX}/anolis-data"*"not used"* ]]
}

@test "225: a data directory that cannot be written into the saved config is a warning" {
    _setup_225
    rm -rf "${PREFIX}/anolis-data"; _data_in "${PREFIX}/data3"
    printf 'runtime: {name: rig, data_dir: %s/anolis-data}\n# p1\n' "${PREFIX}" > "${PREFIX}/config/runtime.yaml"
    _install_rig v2 p2
    printf 'runtime:\n  data_dir: %s/data3\n' "${PREFIX}" > "${PREFIX}/config/runtime.yaml"
    run do_rollback
    [ "$status" -eq 0 ]
    [[ "${output}" == *"could not set runtime.data_dir"*"${PREFIX}/data3"* ]]
}

@test "225: a rollback stopped at runtime.yaml still knows where the data is" {
    _setup_225
    rm -rf "${PREFIX}/anolis-data"; _data_in "${PREFIX}/data3"
    _install_rig v2 p2
    sed -i "s|^  data_dir: .*|  data_dir: ${PREFIX}/data3|" "${PREFIX}/config/runtime.yaml"
    printf '# newer\n' >> "${PREFIX}/config/runtime.yaml"
    mv() { [[ "$*" == *"/.rollback/runtime.yaml "* ]] && exit 9; builtin command mv "$@"; }
    run do_rollback
    unset -f mv
    [ "$status" -eq 9 ]
    [ -f "${PREFIX}/config/runtime.yaml" ]
    # An install would record the half-restored prefix as one version.
    run _install_txn_refuse_stale
    [ "$status" -ne 0 ]
    [[ "${output}" == *"run --rollback again first"* ]]
    run do_rollback
    [ "$status" -eq 0 ]
    _is v1 p1 p1
    grep -qx "  data_dir: ${PREFIX}/data3" "${PREFIX}/config/runtime.yaml"
    run _install_txn_refuse_stale
    [ "$status" -eq 0 ]
}

@test "225: a project that is a relative symlink is restored as one" {
    _setup_225
    command mv "${PREFIX}/projects/rig" "${PREFIX}/real-rig"
    ln -s ../real-rig "${PREFIX}/projects/rig"
    _install_rig v2 p2
    [ ! -L "${PREFIX}/projects/rig" ]
    run do_rollback
    [ "$status" -eq 0 ]
    [ -L "${PREFIX}/projects/rig" ]
    _is v1 p1 p1
}

@test "225: a rollback leaves an unchanged project alone, and says when no runtime.yaml was saved" {
    _setup_225
    ln -s nowhere "${PREFIX}/projects/rig/config/dangling"
    ln -s nowhere "${BATS_TEST_TMPDIR}/dangling"
    _install_rig v2 p1
    ln -sfn nowhere "${PREFIX}/projects/rig/config/dangling"
    rm "${PREFIX}/.prev/state/runtime.yaml"; _prev_files > "${PREFIX}/.prev/meta/files"
    run do_rollback
    [ "$status" -eq 0 ]
    [ ! -e "${PREFIX}/.prev/meta/removed/projects" ]
    [[ "${output}" == *"holds no runtime.yaml"* ]]
}

@test "225: an install stops when runtime.data_dir cannot be written" {
    _setup_225
    printf 'runtime:\n  name: rig\n' > "${PREFIX}/config/runtime.yaml"
    mv() { return 1; }
    run _pin_runtime_data_dir "${PREFIX}/config/runtime.yaml" preserved
    unset -f mv
    [ "$status" -ne 0 ]
    [[ "${output}" == *"could not edit"* ]]
    [ -z "$(ls "${PREFIX}"/config/*.data-dir.* 2>/dev/null)" ]
}

@test "225: a runtime.yaml that is a symlink is saved by its contents" {
    _setup_225
    command mv "${PREFIX}/config/runtime.yaml" "${PREFIX}/config/real.yaml"
    ln -s real.yaml "${PREFIX}/config/runtime.yaml"
    _install_rig v2 p2
    rm "${PREFIX}/config/runtime.yaml"; printf '# newer\n' > "${PREFIX}/config/runtime.yaml"
    run do_rollback
    [ "$status" -eq 0 ]
    _is v1 p1 p1
}

@test "225: a backup stopped while copying leaves the earlier one good for a full rollback" {
    _setup_225
    _install_rig v2 p2
    mkdir -p "${PREFIX}/.prev/.incoming"; printf 'half\n' > "${PREFIX}/.prev/.incoming/anolis-runtime"
    run do_rollback
    [ "$status" -eq 0 ]
    _is v1 p1 p1
}

@test "225: a project that cannot be saved keeps the earlier backup" {
    _setup_225
    _install_rig v2 p2
    cp() { [[ "$*" == *"${PREFIX}/projects/rig"* ]] && return 1; builtin command cp "$@"; }
    BUNDLE_DIR="${BATS_TEST_TMPDIR}/b3"; mkdir -p "${BUNDLE_DIR}/bin" "${BUNDLE_DIR}/projects/rig"
    printf 'v3\n' > "${BUNDLE_DIR}/bin/anolis-runtime"
    run phase_backup
    unset -f cp
    [[ "${output}" == *"the earlier backup is kept"* ]]
    run do_rollback
    _is v1 p1 p1
}

@test "225: a rollback stopped half way is finished by the next one" {
    _setup_225
    _install_rig v2 p2
    # Stopped with the newer project moved aside and the older not yet in place.
    mv() { [[ "$*" == *"/.rollback/projects/rig "* ]] && exit 9; builtin command mv "$@"; }
    run do_rollback
    unset -f mv
    [ "$status" -eq 9 ]
    [ ! -e "${PREFIX}/projects/rig" ]
    run do_rollback
    [ "$status" -eq 0 ]
    _is v1 p1 p1
    [ "$(cat "${PREFIX}/.prev/meta/removed/projects/rig/behaviors/main.xml")" = "<tree p2/>" ]
}

@test "225: --dry-run --rollback says whether the project and config would go back" {
    _setup_225
    _install_rig v2 p2
    run bash "${RUN_AS_ROOT}" "${INSTALL_SH}" --dry-run --rollback --prefix "${PREFIX}"
    [[ "${output}" == *"would restore the project and config/runtime.yaml too"* ]]
    rm "${PREFIX}/.prev/meta/files"
    run bash "${RUN_AS_ROOT}" "${INSTALL_SH}" --dry-run --rollback --prefix "${PREFIX}"
    [[ "${output}" == *"would leave projects/ and config/runtime.yaml"* ]]
    _is v2 p2 p1
}

@test "225: a symlinked projects/ or config/ is refused before anything changes" {
    _setup_225
    _install_rig v2 p2
    local d
    for d in projects config; do
        command mv "${PREFIX}/${d}" "${BATS_TEST_TMPDIR}/elsewhere"
        ln -s "${BATS_TEST_TMPDIR}/elsewhere" "${PREFIX}/${d}"
        run do_rollback
        [ "$status" -ne 0 ]
        [[ "${output}" == *"${d} is a symlink"* ]]
        _is v2 p2 p1
        rm "${PREFIX}/${d}"; command mv "${BATS_TEST_TMPDIR}/elsewhere" "${PREFIX}/${d}"
    done
}

@test "225: a rollback that cannot make every copy changes nothing" {
    _setup_225
    printf 'x@v1\n' > "${PREFIX}/bin/anolis-provider-x"
    _install_rig v2 p2
    printf 'x@v2\n' > "${PREFIX}/bin/anolis-provider-x"
    local what
    for what in state/. .prev/anolis-runtime; do
        cp() { [[ "$*" == *"${what}"* ]] && return 1; builtin command cp "$@"; }
        run do_rollback
        unset -f cp
        [ "$status" -ne 0 ]
        [[ "${output}" == *"Nothing was changed"* ]]
        _is v2 p2 p1
        [ "$(cat "${PREFIX}/bin/anolis-provider-x")" = x@v2 ]
        [ ! -e "${PREFIX}/.rollback" ]
    done
}

@test "phase_backup records the saved runtime version and manifest in .prev/meta (#315)" {
    _setup_backup_dirs
    printf '#!/bin/sh\necho "anolis-runtime 0.1.39"\n' > "${PREFIX}/bin/anolis-runtime"
    chmod +x "${PREFIX}/bin/anolis-runtime"
    printf '{\n  "version": "0.1.39"\n}\n' > "${PREFIX}/manifest.json"
    printf 'runtime-v3\n' > "${BUNDLE_DIR}/bin/anolis-runtime"

    run phase_backup
    [ "$status" -eq 0 ]
    [ "$(cat "${PREFIX}/.prev/meta/runtime-version")" = "anolis-runtime 0.1.39" ]
    cmp -s "${PREFIX}/manifest.json" "${PREFIX}/.prev/meta/manifest.json"
}

@test "phase_backup drops stale metadata when the version cannot be read (#315)" {
    _setup_backup_dirs
    # .prev/meta describes an older backup; the runtime being saved now is not
    # executable, so its version is unknown. A stale name would be a wrong one.
    mkdir -p "${PREFIX}/.prev/meta"
    printf 'anolis-runtime 0.1.1\n' > "${PREFIX}/.prev/meta/runtime-version"
    printf '{}\n' > "${PREFIX}/.prev/meta/manifest.json"
    printf 'runtime-v3\n' > "${BUNDLE_DIR}/bin/anolis-runtime"

    run phase_backup
    [ "$status" -eq 0 ]
    [[ "${output}" == *"could not read the runtime version"* ]]
    [ ! -e "${PREFIX}/.prev/meta/runtime-version" ]
    [ ! -e "${PREFIX}/.prev/meta/manifest.json" ]
}

# ===========================================================================
# --rollback restores the manifest of the install it rolls back to (#345)
# ===========================================================================

# Source install.sh and point it at a prefix under BATS_TEST_TMPDIR. chown and
# systemctl are recording stubs, so nothing outside the temp prefix is touched.
_setup_install_cycle() {
    export ANOLIS_INSTALL_SH_NO_MAIN=1
    source "${INSTALL_SH}"
    set +u  # errexit+pipefail stay on so a non-final assertion fails the test (anolishq/anolis#207)

    PREFIX="${BATS_TEST_TMPDIR}/prefix"
    STUB_LOG="${BATS_TEST_TMPDIR}/stub.log"
    chown() { echo "chown $*" >> "${STUB_LOG}"; }
    systemctl() { echo "systemctl $*" >> "${STUB_LOG}"; }
}

# Install a bundle whose runtime reports <version> and whose manifest names it.
_install_version() {
    local version="$1"
    BUNDLE_DIR="${BATS_TEST_TMPDIR}/bundle-${version}"
    mkdir -p "${BUNDLE_DIR}/bin"
    printf '#!/bin/sh\necho "anolis-runtime %s"\n' "${version}" > "${BUNDLE_DIR}/bin/anolis-runtime"
    chmod +x "${BUNDLE_DIR}/bin/anolis-runtime"
    printf '{\n  "version": "%s"\n}\n' "${version}" > "${BUNDLE_DIR}/manifest.json"

    phase_directories
    phase_backup
    phase_install_binaries
    phase_manifest
}

@test "--rollback restores the manifest of the rolled-back install (#345)" {
    _setup_install_cycle
    _install_version 0.1.43
    _install_version 0.1.44
    grep -q '"version": "0.1.44"' "${PREFIX}/manifest.json"

    run do_rollback
    [ "$status" -eq 0 ]
    [ "$("${PREFIX}/bin/anolis-runtime")" = "anolis-runtime 0.1.43" ]
    cmp -s "${BATS_TEST_TMPDIR}/bundle-0.1.43/manifest.json" "${PREFIX}/manifest.json"
    [[ "${output}" == *"restored manifest.json from .prev/"* ]]
    grep -qx "chown ${ANOLIS_USER}:${ANOLIS_USER} ${PREFIX}/manifest.json" "${STUB_LOG}"

    # The next upgrade's backup then records a manifest that agrees with the
    # runtime version it saves.
    _install_version 0.1.44
    [ "$(cat "${PREFIX}/.prev/meta/runtime-version")" = "anolis-runtime 0.1.43" ]
    grep -q '"version": "0.1.43"' "${PREFIX}/.prev/meta/manifest.json"
}

@test "--rollback of a backup with no saved manifest warns that manifest.json is stale (#345)" {
    _setup_install_cycle
    _install_version 0.1.43
    _install_version 0.1.44
    # A backup taken before .prev/meta existed (#334) has no saved manifest.
    rm -rf "${PREFIX}/.prev/meta"

    run do_rollback
    [ "$status" -eq 0 ]
    [ "$("${PREFIX}/bin/anolis-runtime")" = "anolis-runtime 0.1.43" ]
    [[ "${output}" == *"manifest.json still describes the newer install"* ]]
    grep -q '"version": "0.1.44"' "${PREFIX}/manifest.json"
}

@test "phase_backup does not record a manifest that disagrees with the saved runtime (#345)" {
    _setup_install_cycle
    _install_version 0.1.43
    _install_version 0.1.44
    # A rollback of a backup with no saved manifest leaves the 0.1.44 manifest
    # beside the restored 0.1.43 runtime.
    rm -rf "${PREFIX}/.prev/meta"
    do_rollback
    grep -q '"version": "0.1.44"' "${PREFIX}/manifest.json"

    # The next upgrade backs up the 0.1.43 runtime. The stale manifest must
    # not be recorded as its manifest.
    run _install_version 0.1.44
    [ "$status" -eq 0 ]
    [[ "${output}" == *"not recording it"* ]]
    [ "$(cat "${PREFIX}/.prev/meta/runtime-version")" = "anolis-runtime 0.1.43" ]
    if [[ -e "${PREFIX}/.prev/meta/manifest.json" ]]; then
        grep -q '"version": "0.1.43"' "${PREFIX}/.prev/meta/manifest.json"
    fi

    # So the following rollback restores no stale manifest with a check mark.
    run do_rollback
    [ "$status" -eq 0 ]
    [[ "${output}" != *"restored manifest.json"* ]]
}

# As _setup_install_cycle, but SYSTEMD_DIR (readonly in install.sh) points at
# a temp dir holding a runtime unit, so do_rollback takes its restart branch.
# systemctl and phase_health also print to stdout, so their order against the
# rollback's own messages shows in ${output}.
_setup_install_cycle_with_unit() {
    export ANOLIS_INSTALL_SH_NO_MAIN=1
    local unit_dir="${BATS_TEST_TMPDIR}/systemd"
    mkdir -p "${unit_dir}"
    : > "${unit_dir}/anolis-runtime.service"
    source <(sed "s|^readonly SYSTEMD_DIR=.*|readonly SYSTEMD_DIR=\"${unit_dir}\"|" "${INSTALL_SH}")
    set +u  # errexit+pipefail stay on so a non-final assertion fails the test (anolishq/anolis#207)
    [ "${SYSTEMD_DIR}" = "${unit_dir}" ]

    PREFIX="${BATS_TEST_TMPDIR}/prefix"
    STUB_LOG="${BATS_TEST_TMPDIR}/stub.log"
    chown() { echo "chown $*" >> "${STUB_LOG}"; }
    systemctl() { echo "systemctl $*" >> "${STUB_LOG}"; echo "[stub] systemctl $*"; }
    phase_health() { echo "[stub] phase_health"; }
}

@test "--rollback warns, and still finishes, when the saved manifest cannot be copied (#345)" {
    if [ "$EUID" -eq 0 ]; then
        skip "root reads a mode-000 file"
    fi
    _setup_install_cycle_with_unit
    _install_version 0.1.43
    _install_version 0.1.44
    chmod 000 "${PREFIX}/.prev/meta/manifest.json"

    run do_rollback
    chmod 644 "${PREFIX}/.prev/meta/manifest.json"
    [ "$status" -eq 0 ]
    [[ "${output}" == *"could not restore manifest.json"* ]]
    [[ "${output}" == *"rollback complete"* ]]
    [ "$("${PREFIX}/bin/anolis-runtime")" = "anolis-runtime 0.1.43" ]
    # The failed copy does not skip the restart (#364).
    grep -qxF "systemctl restart anolis-runtime.service" "${STUB_LOG}"
    [[ "${output}" == *"could not restore manifest.json"*"[stub] systemctl restart anolis-runtime.service"*"rollback complete"* ]]
}

# #1250: phase_health notes a runtime that does not answer and a safe state
# that cannot run, an install then fails, and a rollback said "rollback
# complete". Here phase_health is the real one, and STATUS is the body of
# GET /v0/runtime/status, or empty when nothing answers.
_rollback_to_status() {
    _setup_install_cycle_with_unit
    source <(sed -n '/^phase_health() {/,/^}/p' "${INSTALL_SH}")
    _run_registry_available() { return 0; }
    _check_provider_liveness() { :; }
    POLLS="${BATS_TEST_TMPDIR}/polls"
    : >"${POLLS}"
    sleep() { echo "$1" >>"${POLLS}"; }
    STATUS="$1"
    _runtime_curl() { [[ -n "${STATUS}" ]] || return 7; printf '%s' "${STATUS}"; }
    # The unit's main process: PID_0 after the restart, PID_1 once it was watched.
    _runtime_main_pid() { if [[ -s "${POLLS}" ]]; then echo "${PID_1:-}"; else echo "${PID_0:-}"; fi; }
    _install_version 0.1.43
    mkdir -p "${PREFIX}/config"
    printf '%s\n' "${CONFIG:-automation:}" >"${PREFIX}/config/runtime.yaml"
    _install_version 0.1.44
    # As in a backup that an older install.sh made.
    [[ -z "${BINARIES_ONLY:-}" ]] || mv "${PREFIX}/.prev/state" "${BATS_TEST_TMPDIR}/"
    _prev_files >"${BATS_TEST_TMPDIR}/prev.before"
    [[ -z "${FLAG:-}" ]] || parse_args --rollback "${FLAG}"
    run do_rollback
    plain=$(sed 's/\x1b\[[0-9;]*m//g' <<< "${output}")
    echo "${plain}"
    last=$(tail -n 1 <<< "${plain}")
    # The files are those of the previous version either way, the backup is as
    # it was, and the runtime was restarted once.
    [ "$("${PREFIX}/bin/anolis-runtime")" = "anolis-runtime 0.1.43" ]
    grep -q '"version": "0.1.43"' "${PREFIX}/manifest.json"
    _prev_files | cmp - "${BATS_TEST_TMPDIR}/prev.before"
    [ "$(grep -c '^systemctl restart' "${STUB_LOG}")" -eq 1 ]
}

_prev_files() { (cd "${PREFIX}/.prev" && find . -type f -exec sha256sum {} + | sort); }

UNPLANNABLE='{"version":"0.2.0","startup_safe_state":{"on_startup":"safe_state","ran":true,"software_safe_state":"zero","safe_state_achieved":false,"failed_actions":[{"device_handle":"rig/pump0","function":"stop","success":false,"error":"unknown function","cause":"config"}],"skipped_actions":[]}}'
TRIPPED='{"version":"0.2.0","startup_safe_state":{"on_startup":"safe_state","ran":true,"software_safe_state":"zero","safe_state_achieved":false,"failed_actions":[{"device_handle":"rig/pump0","function":"stop","success":false,"error":"refused","cause":"run"}],"skipped_actions":[]}}'

@test "1250: a rollback to a runtime that gives no status fails, and says last what it saw" {
    _rollback_to_status ''
    [ "${status}" -eq 1 ]
    [[ "${plain}" != *"rollback complete"* ]]
    [[ "${last}" == *"rollback: the previous version is in place, but the health check got no status from the runtime within 30 s" ]]
    [[ "${plain}" == *"may still be starting"*"systemctl status anolis-runtime"* ]]
    [[ "${plain}" == *"Another --rollback would restore the same version"*"install a version that works"* ]]
    [[ "${plain}" != *"Fix safety.safe_state"* ]]
}

@test "1250: a rollback to a safe state that cannot run fails, and names the first refused call last" {
    _rollback_to_status "${UNPLANNABLE}"
    [ "${status}" -eq 1 ]
    [[ "${plain}" != *"rollback complete"* ]]
    [[ "${plain}" == *"Fix safety.safe_state in ${PREFIX}/config/runtime.yaml, then: sudo systemctl restart anolis-runtime"* ]]
    [[ "${last}" == *"rollback: the previous version is in place, but safety.safe_state cannot run on this machine's devices (rig/pump0 stop: unknown function)" ]]
    [[ "${plain}" != *"may still be starting"* ]]
}

@test "1250: a failed rollback of the binaries alone says what is still the newer install's" {
    BINARIES_ONLY=1
    _rollback_to_status ''
    [ "${status}" -eq 1 ]
    [[ "${last}" == *"rollback: only the binaries are the previous version's, and the health check got no status from the runtime within 30 s. projects/ and config/runtime.yaml are the newer install's, which may be the cause" ]]
    [[ "${plain}" != *"the previous version is in place"* ]]
}

@test "1250: a rollback to a version that works ends as before, also with a board that is tripped" {
    _rollback_to_status "${TRIPPED}"
    [ "${status}" -eq 0 ]
    [[ "${last}" == *"rollback complete" ]]
    [[ "${plain}" != *"is in place, but"* ]]
}

@test "1250: --no-start does not apply to a rollback: it restarts, and checks" {
    FLAG=--no-start
    _rollback_to_status ''
    [ "${status}" -eq 1 ]
    [[ "${plain}" == *"--no-start does not apply to --rollback"* ]]
    [[ "${plain}" != *"services not started"* ]]
}

@test "1250: without curl a rollback does not say that it is complete, and does not fail" {
    command() { [[ "$1 $2" != "-v curl" ]] || return 1; builtin command "$@"; }
    _rollback_to_status ''
    unset -f command
    [ "${status}" -eq 0 ]
    [[ "${plain}" != *"rollback complete"* ]]
    [[ "${last}" == *"rolled back — health NOT checked (curl not found)" ]]
}

@test "1250: with the API off a rollback does not wait for an answer, and does not fail" {
    CONFIG=$'http:\n  enabled: false\n  port: 8080'
    _rollback_to_status ''
    [ "${status}" -eq 0 ]
    [ ! -s "${POLLS}" ]
    [[ "${last}" == *"rolled back — health NOT checked (the API is off)" ]]
}

# #1254: the same check as an install makes, and the same result.
@test "1254: a rollback to a runtime that crashes fails, also when HTTP cannot be asked" {
    CONFIG=$'http:\n  enabled: false'
    PID_0=200 PID_1=0
    _rollback_to_status ''
    [ "${status}" -eq 1 ]
    [[ "${last}" == *"rollback: the previous version is in place, but the runtime stopped within 15 s of its restart" ]]
    [[ "${plain}" == *"Another --rollback would restore the same version"* ]]
    [[ "${plain}" != *"may still be starting"* && "${plain}" != *"got no status"* ]]
}

@test "1254: a rollback to a runtime that keeps running ends as before when HTTP cannot be asked" {
    CONFIG=$'http:\n  enabled: false'
    PID_0=200 PID_1=200
    _rollback_to_status ''
    [ "${status}" -eq 0 ]
    [[ "${plain}" == *"health: the runtime still runs 15 s after its restart"* ]]
    [[ "${last}" == *"rolled back — health NOT checked (the API is off)" ]]
}
