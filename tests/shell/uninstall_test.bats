#!/usr/bin/env bats
# Tests for `install.sh --uninstall` keeping recorded runtime data (#304), and
# for the guard on the path it removes.
#
# The run journal lives at <prefix>/anolis-data. Before #303 it never came up
# on an installed machine, so `rm -rf <prefix>` lost nothing; now it does. The
# uninstall must keep recorded runs the way it already keeps observability
# data, and say so.
#
# The removal is recursive and runs as root, so the path is refused unless it
# is provably an install prefix. An earlier draft of this fix deleted the
# prefix's children by glob, which turns an empty or `//` prefix into every
# top-level directory on the machine.
#
# rm, rmdir and mv are stubbed in every test: each call is recorded, and carried out
# only when every path operand lies strictly inside this test's fixture. A
# refusal test therefore cannot delete anything even when the guard under test
# is broken -- the guard must not be its own test's safety. systemctl is only
# recorded.
#
# Not covered on its own: the two-component check. Every input that collapses
# to `/` or a top-level directory also lacks bin/anolis-runtime, and a test
# cannot build a marked install at the top level without writing to `/`. The
# marker check refuses those inputs here; the component check stands behind it.

bats_require_minimum_version 1.5.0

INSTALL_SH="${BATS_TEST_DIRNAME}/../../tools/install.sh"

setup() {
    export ANOLIS_INSTALL_SH_NO_MAIN=1
    FIX="$(mktemp -d "${BATS_TEST_TMPDIR}/fx.XXXXXX")"
    [[ -d "${FIX}" && "${FIX}" == /*/* ]] || return 1
    # do_uninstall's paths outside the prefix are in the fixture too.
    mkdir -p "${FIX}/etc/anolis" "${FIX}/etc/systemd"
    SCRIPT="${BATS_TEST_TMPDIR}/install.sh"
    sed -E \
        -e "s|^readonly ([A-Z_]+)=\"/etc/anolis/|readonly \\1=\"${FIX}/etc/anolis/|" \
        -e "s|^readonly SYSTEMD_DIR=.*|readonly SYSTEMD_DIR=\"${FIX}/etc/systemd\"|" \
        "${INSTALL_SH}" >"${SCRIPT}"
    # shellcheck disable=SC1090
    source "${SCRIPT}"
    set +u
    [[ "${SYSTEMD_DIR}" == "${FIX}/etc/systemd" && "${RUNTIME_ENV_FILE}" == "${FIX}/etc/anolis/runtime.env" ]] || return 1
    _obs_provisioned() { return 1; }
    CALLS="${BATS_TEST_TMPDIR}/calls.log"
    : >"${CALLS}"

    # Only the root filesystem is mounted, unless a test says otherwise.
    export ANOLIS_MOUNTINFO="${BATS_TEST_TMPDIR}/mountinfo"
    printf '1 0 8:1 / / rw - ext4 /dev/sda1 rw\n' >"${ANOLIS_MOUNTINFO}"

    P="${FIX}/opt/anolis"
    mkdir -p "${P}/bin" "${P}/config/providers" "${P}/projects/x" "${P}/.prev"
    touch "${P}/bin/anolis-runtime" "${P}/config/runtime.yaml" "${P}/manifest.json" "${P}/.prev/anolis-runtime"
    touch "${FIX}/sentinel"
}

# bats removes its own output file after teardown; let it.
teardown() {
    unset -f rm mv rmdir systemctl find awk
}

_confined() {
    local a
    for a in "$@"; do
        [[ "${a}" == -* ]] && continue
        [[ "${a}" == "${FIX}"/?* && "${a}" != *..* ]] || return 1
    done
}

rm() {
    printf 'rm %s\n' "$*" >>"${CALLS}"
    _confined "$@" || { echo "stub refused: rm $*" >&2; return 99; }
    command rm "$@"
}

mv() {
    printf 'mv %s\n' "$*" >>"${CALLS}"
    _confined "$@" || { echo "stub refused: mv $*" >&2; return 99; }
    command mv "$@"
}

rmdir() {
    printf 'rmdir %s\n' "$*" >>"${CALLS}"
    _confined "$@" || { echo "stub refused: rmdir $*" >&2; return 99; }
    command rmdir "$@"
}

systemctl() { printf 'systemctl %s\n' "$*" >>"${CALLS}"; }

# The guard refused: non-zero, nothing removed or moved, fixture untouched.
# Every check returns explicitly, so this holds when called under `||`, where
# errexit is off.
assert_refused() {
    [ "$status" -ne 0 ] || return 1
    [ -z "${output}" ] || return 1
    [ ! -s "${CALLS}" ] || return 1
    [ -f "${FIX}/sentinel" ] || return 1
    [ -f "${P}/bin/anolis-runtime" ] || return 1
}

# Each input on its own: the call log is reset first, and a failure names it.
assert_each_refused() {
    local input
    for input in "$@"; do
        : >"${CALLS}"
        run --separate-stderr _remove_prefix_keeping_data "${input}"
        assert_refused || { echo "not refused: '${input}' (status ${status})" >&2; return 1; }
    done
}

@test "304: a non-empty anolis-data survives; everything else, dotfiles included, is removed" {
    mkdir -p "${P}/anolis-data/runs"
    printf '{"run":1}\n' >"${P}/anolis-data/runs/index.jsonl"
    chmod 750 "${P}"

    run --separate-stderr _remove_prefix_keeping_data "${P}"
    [ "$status" -eq 0 ]
    [ "${output}" = "${P}/anolis-data" ]

    [ -f "${P}/anolis-data/runs/index.jsonl" ]
    # Only the kept directory remains under the prefix, nothing was left beside
    # it, and the recreated prefix kept its mode.
    [ "$(ls -A "${P}")" = "anolis-data" ]
    [ "$(ls -A "${FIX}/opt")" = "anolis" ]
    [ "$(stat -c '%a' "${P}")" = "750" ]
}

@test "304: an empty anolis-data is not worth keeping -- the whole prefix goes" {
    mkdir -p "${P}/anolis-data"
    run --separate-stderr _remove_prefix_keeping_data "${P}"
    [ "$status" -eq 0 ]
    [ -z "${output}" ]
    [ ! -e "${P}" ]
}

@test "328: a journal holding only empty directories is empty -- the whole prefix goes" {
    # Since #303 the runtime creates anolis-data/runs at startup, so an unused
    # machine has that directory and nothing in it.
    mkdir -p "${P}/anolis-data/runs"
    run --separate-stderr _remove_prefix_keeping_data "${P}"
    [ "$status" -eq 0 ]
    [ -z "${output}" ]
    [ ! -e "${P}" ]
}

@test "328: one file anywhere under anolis-data is a journal worth keeping" {
    mkdir -p "${P}/anolis-data/runs/nested"
    touch "${P}/anolis-data/runs/nested/r.events.jsonl"
    run --separate-stderr _remove_prefix_keeping_data "${P}"
    [ "$status" -eq 0 ]
    [ "${output}" = "${P}/anolis-data" ]
    [ -f "${P}/anolis-data/runs/nested/r.events.jsonl" ]
}

@test "328: a journal walk that fails is not read as empty -- the journal is kept" {
    # find can exit non-zero partway through (EIO, an unreadable directory)
    # having printed nothing; that is "could not tell", not "empty".
    mkdir -p "${P}/anolis-data/runs"
    printf '{"run":1}\n' >"${P}/anolis-data/runs/index.jsonl"
    find() { return 1; }
    run --separate-stderr _remove_prefix_keeping_data "${P}"
    unset -f find
    [ "$status" -eq 0 ]
    [ "${output}" = "${P}/anolis-data" ]
    [ -f "${P}/anolis-data/runs/index.jsonl" ]
}

# The install writes <data_dir>/.anolis-store (#1077). It is the installer's own
# file, not a recording.
_assert_kept() {
    run --separate-stderr _remove_prefix_keeping_data "${P}"
    [ "$status" -eq 0 ] || return 1
    [ "${output}" = "${P}/anolis-data" ] || { echo "not kept: '${output}'" >&2; return 1; }
    [ "$(ls -A "${P}")" = "anolis-data" ] || return 1
}

@test "1147: runs/ and the install's own .anolis-store are not a journal -- the whole prefix goes" {
    mkdir -p "${P}/anolis-data/runs"
    touch "${P}/anolis-data/.anolis-store"
    run --separate-stderr _remove_prefix_keeping_data "${P}"
    [ "$status" -eq 0 ]
    [ -z "${output}" ]
    [ ! -e "${P}" ]
    [ -z "$(ls -A "${FIX}/opt")" ]
}

@test "1147: a journal beside the marker is kept, and the marker with it" {
    mkdir -p "${P}/anolis-data/runs"
    touch "${P}/anolis-data/.anolis-store"
    printf '{"run":1}\n' >"${P}/anolis-data/runs/index.jsonl"
    _assert_kept
    [ "$(cat "${P}/anolis-data/runs/index.jsonl")" = '{"run":1}' ]
    [ -f "${P}/anolis-data/.anolis-store" ]
}

@test "1147: any other file directly under anolis-data is kept, and the marker with it" {
    local name
    for name in notes.txt .anolis-store.bak .anolis-storex x.anolis-store .hidden; do
        mkdir -p "${P}/bin" "${P}/anolis-data"
        touch "${P}/bin/anolis-runtime" "${P}/anolis-data/.anolis-store" "${P}/anolis-data/${name}"
        _assert_kept || { echo "name: ${name}"; return 1; }
        [ -f "${P}/anolis-data/${name}" ]
        [ -f "${P}/anolis-data/.anolis-store" ]
        command rm "${P}/anolis-data/${name}"
    done
}

@test "1147: a .anolis-store deeper down is a file like any other" {
    mkdir -p "${P}/anolis-data/runs"
    touch "${P}/anolis-data/.anolis-store" "${P}/anolis-data/runs/.anolis-store"
    _assert_kept
    [ -f "${P}/anolis-data/runs/.anolis-store" ]
}

@test "1147: a marker with anything written in it is not the install's, and is kept" {
    mkdir -p "${P}/anolis-data/runs"
    printf 'disk 3, spring run\n' >"${P}/anolis-data/.anolis-store"
    _assert_kept
    [ "$(cat "${P}/anolis-data/.anolis-store")" = 'disk 3, spring run' ]
}

@test "1147: only a regular file is the marker" {
    mkdir -p "${P}/anolis-data/runs"
    mkfifo "${P}/anolis-data/.anolis-store"
    _assert_kept
    [ -p "${P}/anolis-data/.anolis-store" ]
}

@test "1147: a prefix with glob characters does not widen what the marker is" {
    P="${FIX}/opt/a*"
    mkdir -p "${P}/bin" "${P}/anolis-data/anolis-data"
    touch "${P}/bin/anolis-runtime" "${P}/anolis-data/anolis-data/.anolis-store"
    _assert_kept
    [ -f "${P}/anolis-data/anolis-data/.anolis-store" ]
}

@test "1147: a symlink in anolis-data is kept, one named .anolis-store included" {
    local link
    for link in runs/link .anolis-store; do
        mkdir -p "${P}/bin" "${P}/anolis-data/runs"
        touch "${P}/bin/anolis-runtime"
        ln -s "${FIX}/sentinel" "${P}/anolis-data/${link}"
        _assert_kept || { echo "link: ${link}"; return 1; }
        [ -L "${P}/anolis-data/${link}" ]
        command rm "${P}/anolis-data/${link}"
    done
    [ -f "${FIX}/sentinel" ]
}

@test "1147: a directory the walk cannot read is kept, marker or not" {
    [ "$(id -u)" -ne 0 ] || skip "root reads every directory"
    mkdir -p "${P}/anolis-data/runs"
    touch "${P}/anolis-data/.anolis-store" "${P}/anolis-data/runs/index.jsonl"
    chmod 000 "${P}/anolis-data/runs"
    _assert_kept || { chmod 700 "${P}/anolis-data/runs"; return 1; }
    chmod 700 "${P}/anolis-data/runs"
    [ -f "${P}/anolis-data/runs/index.jsonl" ]
}

@test "1147: a walk that fails keeps a journal that shows only the marker" {
    mkdir -p "${P}/anolis-data/runs"
    touch "${P}/anolis-data/.anolis-store"
    # Each walk on its own: the deep one, then the one of the top level.
    local fail
    for fail in "-mindepth 2" "-maxdepth 1"; do
        mkdir -p "${P}/bin"
        touch "${P}/bin/anolis-runtime"
        find() { [[ "$*" != *"${fail}"* ]] && command find "$@"; }
        _assert_kept || { unset -f find; echo "failing: ${fail}"; return 1; }
        unset -f find
    done
    [ -f "${P}/anolis-data/.anolis-store" ]
}

@test "304: no anolis-data at all -- the whole prefix goes (pre-#303 machines)" {
    run --separate-stderr _remove_prefix_keeping_data "${P}"
    [ "$status" -eq 0 ]
    [ -z "${output}" ]
    [ ! -e "${P}" ]
}

@test "304: the prefix is removed by its canonical path, as one rm that stays on its filesystem" {
    mkdir -p "${FIX}/opt/other"
    run --separate-stderr _remove_prefix_keeping_data "${FIX}/opt/other/../anolis"
    [ "$status" -eq 0 ]
    [ ! -e "${P}" ]
    [ "$(cat "${CALLS}")" = "rm -rf --one-file-system -- ${P}" ]
}

@test "304: an empty, unset, relative or root-collapsing prefix is refused" {
    assert_each_refused "" "." ".." "relative/path" "/" "//" "///" "///x" "/./" "/a/.." "/opt" "/opt/"
    : >"${CALLS}"
    run --separate-stderr _remove_prefix_keeping_data
    assert_refused
}

@test "304: a relative path is refused even when it names a real install" {
    cd "${FIX}/opt"
    assert_each_refused "anolis" "./anolis"
}

@test "304: a path with a control character is refused" {
    mkdir -p "${P}"$'\n'
    assert_each_refused "${P}"$'\n' "${P}"$'\t'
}

@test "304: a symlink to an install is refused, however it is spelled, and the install survives" {
    ln -s "${P}" "${FIX}/link"
    mkdir -p "${FIX}/x"
    assert_each_refused "${FIX}/link" "${FIX}/link/" "${FIX}/link//" "${FIX}/link/." "${FIX}/link/projects/.."
    [ -L "${FIX}/link" ]
}

@test "304: a directory that is not an anolis install is refused, manifest.json or not" {
    command rm "${P}/bin/anolis-runtime"
    run --separate-stderr _remove_prefix_keeping_data "${P}"
    [ "$status" -ne 0 ]
    [ ! -s "${CALLS}" ]
    [ -f "${P}/manifest.json" ]
}

@test "304: \$HOME, or a directory holding it, is refused" {
    HOME="${P}" assert_each_refused "${P}"
    HOME="${P}/projects/x" assert_each_refused "${P}"
}

@test "304: a prefix that is a mount root is refused" {
    printf '2 1 8:2 / %s rw - ext4 /dev/sda2 rw\n' "${P}" >>"${ANOLIS_MOUNTINFO}"
    assert_each_refused "${P}"
}

@test "304: a prefix with a mount below it is refused" {
    printf '3 1 8:3 / %s rw - ext4 /dev/sda3 rw\n' "${P}/anolis-data" >>"${ANOLIS_MOUNTINFO}"
    assert_each_refused "${P}"
}

@test "304: a mount table entry is matched after unescaping (a space is \\040)" {
    local spaced="${FIX}/opt/ano lis"
    mkdir -p "${spaced}/bin"
    touch "${spaced}/bin/anolis-runtime"
    printf '5 1 8:5 / %s/opt/ano\\040lis rw - ext4 /dev/sda5 rw\n' "${FIX}" >>"${ANOLIS_MOUNTINFO}"
    assert_each_refused "${spaced}"
    [ -f "${spaced}/bin/anolis-runtime" ]
}

@test "304: an unreadable mount table is refused, not skipped" {
    ANOLIS_MOUNTINFO="${BATS_TEST_TMPDIR}/no-such-mountinfo" assert_each_refused "${P}"
}

# --- #1155: runtime.data_dir elsewhere under the prefix -----------------------

# Install a runtime.yaml that sets data_dir to <value>, as the install does it.
_config() {  # [<data_dir>]
    PREFIX="${P}"
    printf 'runtime:\n  name: x\n%s\nhttp:\n  port: 8080\n' "${1:+  data_dir: $1}" >"${P}/config/runtime.yaml"
    _pin_runtime_data_dir "${P}/config/runtime.yaml" new >/dev/null
}

_journal() { mkdir -p "$1/runs" && printf '{"run":1}\n' >"$1/runs/index.jsonl"; }
_latch() { mkdir -p "$1/estop" && printf '{}\n' >"$1/estop/00000000deadbeef.json"; }

_unit() {
    printf '[Service]\nWorkingDirectory=%s\nExecStart=%s/bin/anolis-runtime\n' "${P}" "${P}" >"${SYSTEMD_DIR}/anolis-runtime.service"
    printf 'ANOLIS_API_TOKEN=fake\n' >"${RUNTIME_ENV_FILE}"
}

# Everything under the fixture: names, types, modes, times and link targets.
_state() { command find "${FIX}" -printf '%p %y %m %T@ %l %s\n' | LC_ALL=C sort; }

# do_uninstall in a process of its own, with the stubs: `run` turns errexit off
# in what it calls, and install.sh runs with it on.
_do_uninstall() {
    local stubs
    stubs=$(declare -f _confined rm mv rmdir systemctl _obs_provisioned)
    # What a test stubs besides.
    stubs+=$'\n'$(declare -f find awk || true)
    FIX="${FIX}" CALLS="${CALLS}" P="${P}" bash -c '
        source "$1"
        eval "$2"
        [[ $- == *e* && $- == *u* && $(type -t rm) == function && $(type -t rmdir) == function ]] || exit 97
        PREFIX="${P}"
        do_uninstall
    ' _ "${SCRIPT}" "${stubs}"
}

# --uninstall stops, says each <text>, and has changed and called nothing.
_stops() {  # <text>...
    local before text
    _unit
    before=$(_state)
    : >"${CALLS}"
    run _do_uninstall
    [ "$status" -eq 1 ] || { echo "not refused (${status}): ${output}"; return 1; }
    for text in "nothing was changed" "$@"; do
        [[ "${output}" == *"${text}"* ]] || { echo "no '${text}' in: ${output}"; return 1; }
    done
    [ ! -s "${CALLS}" ] || { cat "${CALLS}"; return 1; }
    [ "$(_state)" = "${before}" ] || { diff <(echo "${before}") <(_state); return 1; }
}

_uninstalls() {  # to the end
    _unit
    run _do_uninstall
    [ "$status" -eq 0 ] && [[ "${output}" == *"uninstall complete"* ]] || { echo "${output}"; return 1; }
    [ ! -e "${P}/bin" ] && [ ! -e "${RUNTIME_ENV_FILE}" ] && [ ! -e "${SYSTEMD_DIR}/anolis-runtime.service" ]
}

# The line of the message that names <dir>, whole.
_names() { grep -qxF "    $1" <<<"${output}" || { echo "not named: $1 in: ${output}"; return 1; }; }

@test "1155: ../anolis-data is the default place: kept, as before" {
    _config ../anolis-data
    grep -qx "  data_dir: ${P}/anolis-data" "${P}/config/runtime.yaml"
    _journal "${P}/anolis-data"
    _uninstalls
    [ -f "${P}/anolis-data/runs/index.jsonl" ]
    [ "$(ls -A "${P}")" = "anolis-data" ]
}

@test "1155: a relative data_dir under config/ that holds a journal stops the uninstall" {
    _config data
    _journal "${P}/config/data"
    _stops
    _names "${P}/config/data"
}

@test "1155: an absolute data_dir under the prefix that holds a journal stops it, until it is moved" {
    _config "${P}/journal"
    _journal "${P}/journal"
    _stops
    _names "${P}/journal"
    command mv "${P}/journal" "${FIX}/journal"
    _uninstalls
    [ ! -e "${P}" ]
    [ -f "${FIX}/journal/runs/index.jsonl" ]
}

@test "1155: a data_dir outside the prefix is not touched, as before" {
    _config "${FIX}/srv/anolis"
    _journal "${FIX}/srv/anolis"
    _uninstalls
    [ ! -e "${P}" ]
    [ -f "${FIX}/srv/anolis/runs/index.jsonl" ]
}

@test "1155: any file in the configured data_dir counts, and an empty one does not" {
    local file
    _config "${P}/journal"
    for file in notes.txt estop/00000000deadbeef.json estop/x.cleared runs/r.events.jsonl; do
        mkdir -p "${P}/journal/estop" "${P}/journal/runs"
        touch "${P}/journal/.anolis-store" "${P}/journal/${file}"
        _stops || { echo "file: ${file}"; return 1; }
        _names "${P}/journal"
        command rm "${P}/journal/${file}"
    done
    # Empty directories and the install's own marker are no data.
    _uninstalls
    [ ! -e "${P}" ]
}

@test "1155: a data_dir that cannot be walked stops it" {
    [ "$(id -u)" -ne 0 ] || skip "root reads every directory"
    _config "${P}/journal"
    mkdir -p "${P}/journal/runs"
    chmod 000 "${P}/journal/runs"
    # The first look, on its own: the second is made to find nothing.
    find() { [[ "$1" == . ]] || command find "$@"; }
    _stops || { chmod 700 "${P}/journal/runs"; return 1; }
    _names "${P}/journal"
    unset -f find
    # The second, on its own.
    command rm "${P}/config/runtime.yaml"
    _stops "could not search ${P}" || { chmod 700 "${P}/journal/runs"; return 1; }
    chmod 700 "${P}/journal/runs"
}

@test "1155: a data_dir reached through .. or a link is judged by where it is" {
    # .. is resolved as the runtime does, before any link: here opt/other/.. is
    # opt/, and not etc/.
    ln -s "${FIX}/etc/systemd" "${FIX}/opt/other"
    _config "${FIX}/opt/other/../anolis/journal"
    mkdir "${P}/journal"
    touch "${P}/journal/x"
    _stops
    _names "${P}/journal"
    # From outside the prefix into it, the directory itself or one above it.
    ln -s "${P}/journal" "${FIX}/link"
    ln -s "${P}" "${FIX}/up"
    local dir
    for dir in "${FIX}/link" "${FIX}/up/journal"; do
        _config "${dir}"
        _stops || { echo "dir: ${dir}"; return 1; }
        _names "${P}/journal"
    done
}

@test "1155: files a link inside or outside the prefix brings in count, journal names or not" {
    # Only the first look follows a link, so the names are not a journal's.
    mkdir -p "${P}/store"
    touch "${P}/store/x"
    ln -s "${P}/store" "${FIX}/link"
    _config "${FIX}/link"
    _stops
    _names "${P}/store"
    mkdir "${FIX}/srv"
    ln -s "${P}/store" "${FIX}/srv/runs"
    _config "${FIX}/srv"
    _stops
    _names "${P}/store"
    # The default place, as a link to another directory under the prefix.
    ln -s "${P}/store" "${P}/anolis-data"
    _config
    _stops
    _names "${P}/store"
    command rm "${P}/config/runtime.yaml"
    _stops
    _names "${P}/store"
}

@test "1155: a data_dir under the prefix that is a link out of it does not stop it: only the link goes" {
    _journal "${FIX}/disk"
    ln -s "${FIX}/disk" "${P}/journal"
    _config "${P}/journal"
    _uninstalls
    [ ! -e "${P}" ]
    [ -f "${FIX}/disk/runs/index.jsonl" ]
}

@test "1155: a data_dir the install itself fills counts only with a journal or a latch in it" {
    local rel
    mkdir -p "${P}/projects/x/config" "${P}/telemetry-export/venv"
    touch "${P}/projects/x/config/provider-a.yaml" "${P}/telemetry-export/venv/x"
    for rel in "" /config /projects/x /projects/x/config /bin /.prev; do
        _config "${P}${rel}"
        _journal "${P}${rel}"
        _stops || { echo "journal in '${rel}'"; return 1; }
        _names "${P}${rel}/runs"
        command rm -r "${P}${rel}/runs"
        _latch "${P}${rel}"
        _stops || { echo "latch in '${rel}'"; return 1; }
        _names "${P}${rel}/estop"
        command rm -r "${P}${rel}/estop"
        # Any file in its runs/ or estop/ counts.
        mkdir -p "${P}${rel}/estop"
        touch "${P}${rel}/estop/x.cleared"
        _stops || { echo "note in '${rel}'"; return 1; }
        command rm -r "${P}${rel}/estop"
    done
    _config "${P}/config"
    _uninstalls
    [ ! -e "${P}" ]
}

@test "1155: a data_dir above the prefix is outside it" {
    _config "${FIX}/opt"
    _journal "${FIX}/opt"
    _uninstalls
    [ ! -e "${P}" ]
    [ -f "${FIX}/opt/runs/index.jsonl" ]
}

@test "1155: data of an earlier data_dir, or in a backup, stops it, whatever the config names" {
    local rel
    _config ../anolis-data
    _journal "${P}/anolis-data"
    for rel in old/data projects/x/data .prev/state/projects/x/data config/anolis-data; do
        _journal "${P}/${rel}"
        _latch "${P}/${rel}"
        _stops || { echo "in ${rel}"; return 1; }
        _names "${P}/${rel}/runs"
        _names "${P}/${rel}/estop"
        [[ "${output}" != *"  ${P}/anolis-data"* ]]
        command rm -r "${P:?}/${rel}"
    done
    _uninstalls
    [ -f "${P}/anolis-data/runs/index.jsonl" ]
}

@test "1155: with no data_dir in the config, the place beside it counts" {
    printf 'runtime:\n  name: x\n' >"${P}/config/runtime.yaml"
    mkdir -p "${P}/config/anolis-data"
    touch "${P}/config/anolis-data/x"
    _stops
    _names "${P}/config/anolis-data"
}

@test "1155: a config that cannot be read stops it, and moved away the prefix is searched instead" {
    local cfg="${P}/config/runtime.yaml" form
    while IFS= read -r form; do
        printf "${form}\n" >"${cfg}"
        _stops "${cfg}" "Or move that file out" || { echo "form: ${form}"; return 1; }
    done <<'FORMS'
runtime: {data_dir: /x}
runtime: &r\n  data_dir: /x
{runtime: {data_dir: /x}}
d: &d /x\nruntime:\n  data_dir: *d
b: &b\n  data_dir: /x\nruntime:\n  <<: *b
runtime:\n  data_dir: &d /x
runtime:\n  data_dir: !!str /x
runtime:\n  data_dir: |\n    /x
runtime:\n  data_dir:\n    /x
runtime:\n  data_dir: "/x
runtime:\n  data_dir: "/x\\x20y"
runtime:\n  data_dir: "/x\\/y"
runtime:\n  data_dir: /x\n    y
runtime:\n  data_dir: /x\n    y\n  name: z
runtime:\n  data_dir: ~
runtime:\n  data_dir: Null
runtime:\n  data_dir: NULL
runtime:\n  data_dir: null
runtime:\n  data_dir: ""
runtime:\n  data_dir:
FORMS
    command rm "${cfg}"
    mkdir "${cfg}"
    _stops "${cfg}"
    rmdir "${cfg}"
    ln -s "${FIX}/nowhere" "${cfg}"
    _stops "${cfg}"
    command rm "${cfg}"
    # The message names the trouble, and its line.
    printf 'runtime:\n  data_dir: /x\nsafety:\n  "dev 1": x\n' >"${cfg}"
    _stops "a quoted mapping key (line 4)"
    printf 'd: &d /x\nruntime:\n  data_dir: *d\n' >"${cfg}"
    _stops "an anchor, alias or tag on runtime.data_dir (line 3)"
    printf 'd: &d x\nruntime:\n  name: *d\nhttp:\n  port: 80\n' >"${cfg}"
    _stops "an alias (*) (line 3)"
    printf 'runtime:\n  data_dir: "/a\\x20b"\n' >"${cfg}"
    _stops "an escape sequence in runtime.data_dir (line 2)"
    command rm "${cfg}"
    # The way out: no config. A journal is still found, and without one it goes.
    _journal "${P}/journal"
    _stops
    _names "${P}/journal/runs"
    command rm -r "${P}/journal"
    _uninstalls
    [ ! -e "${P}" ]
}

@test "1155: a config the reader fails on, or that nobody may read, stops it" {
    _config "${P}/journal"
    awk() { return 2; }
    _stops "${P}/config/runtime.yaml"
    unset -f awk
    [ "$(id -u)" -ne 0 ] || skip "root reads every file"
    chmod 000 "${P}/config/runtime.yaml"
    _stops "${P}/config/runtime.yaml"
}

@test "1155: a prefix or data_dir with a space or glob characters" {
    P="${FIX}/opt/a [b]* c"
    mkdir -p "${P}/bin" "${P}/config"
    touch "${P}/bin/anolis-runtime"
    _config "${P}/my journal"
    _journal "${P}/my journal"
    _stops
    _names "${P}/my journal"
    [ "$(grep -c "my journal" <<<"${output}")" -eq 1 ]
    command mv "${P}/my journal" "${P}/anolis-data"
    _config
    _uninstalls
    [ -f "${P}/anolis-data/runs/index.jsonl" ]
}

@test "1155: a one-line http block does not stop it: the data_dir can be read" {
    printf 'runtime:\n  data_dir: %s\nhttp: {port: 80}\n' "${P}/journal" >"${P}/config/runtime.yaml"
    _uninstalls
    [ ! -e "${P}" ]
}

@test "1155: a relative data_dir of a linked runtime.yaml is beside the file it links to" {
    mkdir -p "${P}/projects/x/config" "${P}/projects/x/data"
    printf 'runtime:\n  data_dir: ../data\n' >"${P}/projects/x/config/runtime.yaml"
    ln -sf ../projects/x/config/runtime.yaml "${P}/config/runtime.yaml"
    touch "${P}/projects/x/data/notes"
    _stops
    _names "${P}/projects/x/data"
}

@test "1155: an event file alone, in a directory no config names, stops it" {
    _config ../anolis-data
    mkdir -p "${P}/old/runs"
    touch "${P}/old/runs/r.events.jsonl"
    _stops
    _names "${P}/old/runs"
}

@test "1155: a search that finds a journal and then fails is not taken for a finished one" {
    _config ../anolis-data
    _journal "${P}/old"
    find() { command find "$@"; [[ "$1" != . ]]; }
    _stops "could not search ${P}"
    [[ "${output}" != *"holds recorded data"* ]]
}

@test "1155: only a file directly in estop/ or runs/ is a latch or an event file" {
    _config ../anolis-data
    mkdir -p "${P}/projects/estop/config" "${P}/projects/runs/config"
    touch "${P}/projects/estop/config/x.json" "${P}/projects/runs/config/x.events.jsonl"
    _uninstalls
    [ ! -e "${P}" ]
}

@test "1155: a link in runs/ or estop/ of a data_dir stops it, though its target is outside" {
    _config "${P}/journal"
    _journal "${FIX}/srv"
    mkdir "${P}/journal"
    ln -s "${FIX}/srv/runs" "${P}/journal/runs"
    _stops
    _names "${P}/journal"
}

@test "1155: a refusal says to stop the runtime before anything is moved" {
    _config "${P}/journal"
    _journal "${P}/journal"
    _stops "Stop the runtime first" "systemctl stop anolis-runtime"
    [[ "${output}" == *"systemctl stop anolis-runtime"*"Move this out of"* ]]
}

@test "1155: data first written until the unit stops is found, and nothing is removed" {
    _config "${P}/journal"
    mkdir "${P}/journal"
    _unit
    systemctl() {
        printf 'systemctl %s\n' "$*" >>"${CALLS}"
        [[ "$1" != stop ]] || { mkdir -p "${P}/journal/estop" && printf '{}\n' >"${P}/journal/estop/0.json"; }
    }
    run _do_uninstall
    [ "$status" -eq 1 ]
    [ "$(cat "${CALLS}")" = "systemctl stop anolis-runtime.service" ]
    [ -f "${P}/journal/estop/0.json" ]
    [ -f "${P}/bin/anolis-runtime" ]
    [ -f "${RUNTIME_ENV_FILE}" ]
    [ -f "${SYSTEMD_DIR}/anolis-runtime.service" ]
    _names "${P}/journal"
    [[ "${output}" == *"stopped anolis-runtime.service, and removed nothing"* ]]
    [[ "${output}" == *"systemctl start anolis-runtime.service"* ]]
    [[ "${output}" != *"nothing was changed"* ]]
    [[ "${output}" != *"Stop the runtime first"* ]]
}

@test "1155: a unit that does not stop is said to run still, when there is data by then" {
    _config "${P}/journal"
    mkdir "${P}/journal"
    _unit
    systemctl() { [[ "$1" != stop ]] || { touch "${P}/journal/x"; return 1; }; }
    run _do_uninstall
    [ "$status" -eq 1 ]
    [[ "${output}" == *"could not stop anolis-runtime.service, and removed nothing"* ]]
    [[ "${output}" == *"Stop the runtime first"* ]]
}

@test "1155: when one unit stops and the runtime does not, the refusal says both, and how to go back" {
    _config "${P}/journal"
    mkdir "${P}/journal"
    _unit
    cp "${SYSTEMD_DIR}/anolis-runtime.service" "${SYSTEMD_DIR}/anolis-telemetry-export.service"
    systemctl() {
        [[ "$1" == stop && "$2" == anolis-runtime.service ]] || return 0
        touch "${P}/journal/x"
        return 1
    }
    run _do_uninstall
    [ "$status" -eq 1 ]
    [[ "${output}" == *"could not stop anolis-runtime.service, stopped anolis-telemetry-export.service, and removed nothing"* ]]
    [[ "${output}" == *"Stop the runtime first"* ]]
    [[ "${output}" == *"systemctl start anolis-telemetry-export.service"* ]]
}

@test "1155: a search that fails after the units stopped says how to go back" {
    [ "$(id -u)" -ne 0 ] || skip "root reads every directory"
    _config ../anolis-data
    _unit
    systemctl() { [[ "$1" != stop ]] || { mkdir "${P}/locked"; chmod 000 "${P}/locked"; }; }
    run _do_uninstall
    chmod 700 "${P}/locked"
    [ "$status" -eq 1 ]
    [[ "${output}" == *"could not search ${P}"*"stopped anolis-runtime.service, and removed nothing"* ]]
    [[ "${output}" == *"systemctl start anolis-runtime.service"* ]]
}

@test "1155: each directory is named once, whatever is beside it, and as the shell takes it" {
    _config "${P}/j"
    _journal "${P}/j"
    _journal "${P}/j-b"
    _journal "${P}/a"$'\n'"b"
    _stops
    _names "${P}/j"
    _names "${P}/j-b/runs"
    [ "$(grep -c "^    ${P}/j/" <<<"${output}")" -eq 0 ]
    [[ "${output}" == *"    \$'${P}/a\\nb/runs'"* ]] || { echo "${output}"; return 1; }
}

@test "1155: a data_dir beside what the install puts in observability/ counts with any file" {
    mkdir -p "${P}/observability/grafana" "${P}/observability/data"
    touch "${P}/observability/README.md" "${P}/observability/data/notes"
    _config "${P}/observability/data"
    _stops
    _names "${P}/observability/data"
}
