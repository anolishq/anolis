#!/usr/bin/env bats
# #1235: .ci/apt-install.sh stops a download that hangs and tries it once more,
# and never stops dpkg. sudo and apt-get are stubs on PATH; timeout is real.

ROOT="${BATS_TEST_DIRNAME}/../.."
SCRIPT="${ROOT}/.ci/apt-install.sh"

setup() {
    export STATE="${BATS_TEST_TMPDIR}"
    export CALLS="${STATE}/calls"
    export APT_LIMIT=1
    # How many calls of apt-get, from the first, hang or fail.
    export HANGS=0 FAILURES=0
    : > "${CALLS}"
    : > "${STATE}/pids"
    mkdir "${STATE}/stubs"

    # As with the real one, a signal to sudo from its caller does not reach the
    # command: that runs in a session of its own.
    cat > "${STATE}/stubs/sudo" <<'STUB'
#!/usr/bin/env bash
echo "sudo $1" >> "${CALLS}"
exec setsid --wait "$@"
STUB

    # As the real one does, it holds a lock while it runs, downloads in child
    # processes, and fails at once when another process has the lock.
    cat > "${STATE}/stubs/apt-get" <<'STUB'
#!/usr/bin/env bash
echo "apt-get $*" >> "${CALLS}"
calls=$(grep -c '^apt-get' "${CALLS}")
exec 9> "${STATE}/lock"
flock -n 9 || { echo "E: Could not get lock" >&2; exit 100; }
[[ "$1" != update ]] || sleep "${UPDATE_SECONDS:-0}"
if [[ ${calls} -le ${HANGS} || ( -n "${HANG_PACKAGES:-}" && "$*" == *--download-only* ) ]]; then
    [[ -z "${IGNORE_TERM:-}" ]] || trap '' TERM
    sleep 60 < /dev/null > /dev/null 2>&1 3>&- 9>&- &
    echo "$$ $!" >> "${STATE}/pids"
    exec < /dev/null > /dev/null 2>&1 3>&-
    while ! wait; do :; done
    exit 0
fi
[[ ${calls} -gt ${FAILURES} ]] || { echo "E: Failed to fetch" >&2; exit 100; }
if [[ "$*" == *--no-download* ]]; then
    sleep "${DPKG_SECONDS:-0}"
    [[ -z "${DPKG_FAILS:-}" ]] || exit 100
    echo "configured" >> "${STATE}/dpkg"
fi
STUB
    chmod +x "${STATE}"/stubs/*
    export PATH="${STATE}/stubs:${PATH}"
}

# Fails when one of the given processes still runs.
ended() {
    local pid
    for pid in "$@"; do
        if kill -0 "${pid}" 2> /dev/null; then
            echo "process ${pid} still runs"
            return 1
        fi
    done
}

teardown() {
    local pid
    for pid in $(< "${STATE}/pids"); do
        kill -9 "${pid}" 2> /dev/null || true
    done
}

@test "a download that works is not repeated" {
    run "${SCRIPT}" ninja-build g++
    [ "$status" -eq 0 ]
    [ "$(grep '^apt-get' "${CALLS}")" = "apt-get update
apt-get install -y --download-only ninja-build g++
apt-get install -y --no-download ninja-build g++" ]
    [[ "$output" != *"::"* ]]
}

@test "an update that hangs is stopped with its children, and tried again" {
    export HANGS=1
    run "${SCRIPT}" jq
    read -ra pids < "${STATE}/pids"
    [ "${#pids[@]}" -eq 2 ]
    ended "${pids[@]}"
    [ "$status" -eq 0 ]
    [[ "$output" == *"::warning::The package download ran over 1 seconds and was stopped; trying once more"* ]]
    [[ "$output" != *"Could not get lock"* ]]
    [ "$(< "${STATE}/dpkg")" = "configured" ]
}

@test "a download that hangs twice fails and says so, without an install" {
    export HANGS=2
    run "${SCRIPT}" jq
    mapfile -t pids < <(tr ' ' '\n' < "${STATE}/pids")
    [ "${#pids[@]}" -eq 4 ]
    ended "${pids[@]}"
    [ "$status" -eq 1 ]
    [[ "$output" == *"::error::The package download ran over 1 seconds and was stopped, on the second try too"* ]]
    [ "$(grep -c '^apt-get' "${CALLS}")" -eq 2 ]
    [ ! -e "${STATE}/dpkg" ]
}

@test "a slow update leaves the packages only the rest of its try" {
    export APT_LIMIT=4 UPDATE_SECONDS=3 HANG_PACKAGES=1
    SECONDS=0
    run "${SCRIPT}" jq
    # Two tries of 4 seconds. With a limit for each command it took 14.
    [ "${SECONDS}" -lt 12 ]
    [ "$status" -eq 1 ]
    [[ "$output" == *"::error::The package download ran over 4 seconds and was stopped, on the second try too"* ]]
    [ "$(grep -c -- '--download-only' "${CALLS}")" -eq 2 ]
}

@test "a try with no time left still has a limit" {
    export APT_LIMIT=0 HANG_PACKAGES=1
    SECONDS=0
    run "${SCRIPT}" jq
    [ "${SECONDS}" -lt 20 ]
    [ "$status" -eq 1 ]
}

@test "an apt-get that ignores SIGTERM is killed" {
    export HANGS=1 IGNORE_TERM=1
    SECONDS=0
    run "${SCRIPT}" jq
    # Not by the stub's own end, after 60 seconds.
    [ "${SECONDS}" -lt 40 ]
    read -ra pids < "${STATE}/pids"
    ended "${pids[0]}"
    [ "$status" -eq 0 ]
    [[ "$output" == *"::warning::"*"was stopped; trying once more"* ]]
}

@test "a download that fails is tried again, and its exit status reported" {
    export FAILURES=1
    run "${SCRIPT}" jq
    [ "$status" -eq 0 ]
    [[ "$output" == *"::warning::The package download failed (exit 100); trying once more"* ]]

    : > "${CALLS}"
    export FAILURES=2
    run "${SCRIPT}" jq
    [ "$status" -eq 1 ]
    [[ "$output" == *"::error::The package download failed (exit 100), on the second try too"* ]]
}

@test "the install itself has no limit here" {
    export DPKG_SECONDS=3
    run "${SCRIPT}" jq
    [ "$status" -eq 0 ]
    [ "$(< "${STATE}/dpkg")" = "configured" ]
}

@test "an install that fails ends the script with its exit status" {
    export DPKG_FAILS=1
    run "${SCRIPT}" jq
    [ "$status" -eq 100 ]
    [ "$(grep -c -- '--no-download' "${CALLS}")" -eq 1 ]
}

@test "no package is a usage error" {
    run "${SCRIPT}"
    [ "$status" -eq 64 ]
    [ ! -s "${CALLS}" ]
}

@test "every workflow step that installs packages uses the script and has a limit" {
    run grep -rn 'apt-get' "${ROOT}/.github/workflows"
    [ "$status" -eq 1 ]
    steps=$(grep -rhB1 'run: .ci/apt-install.sh' "${ROOT}/.github/workflows")
    scripts=$(grep -c 'run: .ci/apt-install.sh' <<< "${steps}")
    [ "${scripts}" -ge 1 ]
    [ "$(grep -c 'timeout-minutes: 8$' <<< "${steps}")" -eq "${scripts}" ]
}
