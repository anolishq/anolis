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
# rm and mv are stubbed in every test: each call is recorded, and carried out
# only when every path operand lies strictly inside this test's fixture. A
# refusal test therefore cannot delete anything even when the guard under test
# is broken -- the guard must not be its own test's safety.
#
# Not covered on its own: the two-component check. Every input that collapses
# to `/` or a top-level directory also lacks bin/anolis-runtime, and a test
# cannot build a marked install at the top level without writing to `/`. The
# marker check refuses those inputs here; the component check stands behind it.

bats_require_minimum_version 1.5.0

INSTALL_SH="${BATS_TEST_DIRNAME}/../../tools/install.sh"

setup() {
    export ANOLIS_INSTALL_SH_NO_MAIN=1
    source "${INSTALL_SH}"
    set +u

    FIX="$(mktemp -d "${BATS_TEST_TMPDIR}/fx.XXXXXX")"
    [[ -d "${FIX}" && "${FIX}" == /*/* ]] || return 1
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
    unset -f rm mv find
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
