#!/usr/bin/env bats
# #1246: waits in the observability step that had no limit. An InfluxDB that
# never gets ready, or a service that takes a request and never answers, held up
# the install for good.
#
# The limits are 10 s here, so that a loaded machine does not run into one, and
# a test of something that hangs sets its own, shorter one. What hangs is a real process that would run
# for 30 s and that writes its pid, so a test also sees whether it was ended.
# systemctl, journalctl and influx are programs, because timeout(1) runs them.

INSTALL_SH="${BATS_TEST_DIRNAME}/../../tools/install.sh"

setup() {
    export ANOLIS_INSTALL_SH_NO_MAIN=1
    T="${BATS_TEST_TMPDIR}"
    ETC="${T}/etc/anolis"
    mkdir -p "${ETC}" "${T}/root/.influxdbv2" "${T}/bin"
    # shellcheck disable=SC1090
    source <(sed -E \
        -e "s|^readonly ([A-Z_]+)=\"/etc/anolis/|readonly \\1=\"${ETC}/|" \
        -e "s|^readonly INFLUX_CLI_CONFIG=.*|readonly INFLUX_CLI_CONFIG=\"${T}/root/.influxdbv2/configs\"|" \
        -e "s|^readonly (INFLUX_START_LIMIT\|INFLUX_CLI_LIMIT)=.*|\\1=10|" \
        "${INSTALL_SH}")
    set +u
    [[ "${OBSERVABILITY_ENV_FILE}" == "${ETC}/observability.env" ]]
    [[ "${INFLUX_CLI_CONFIG}" == "${T}/"* ]]
    export CALLS="${T}/calls.log" PIDS="${T}/pids"
    : >"${CALLS}"
    : >"${PIDS}"
    cat >"${T}/bin/hang" <<'STUB'
#!/usr/bin/env bash
echo "$$" >>"${PIDS}"
exec sleep 30
STUB
    chmod +x "${T}/bin/hang"
    PATH="${T}/bin:${PATH}"

    local name
    for name in curl apt-get dpkg sleep _obs_apt_repos _obs_write_influx_dropin _obs_setup_influx _obs_provision_grafana; do
        eval "${name}() { printf '%s\n' \"${name} \$*\" >>\"\${CALLS}\"; }"
    done
    # START says what a start or restart does; MAIN_PID, CONTROL_PID and
    # INVOCATION are what the unit has. A start can write a file NEW_MAIN_PID,
    # which counts from then on.
    export START=true MAIN_PID=0 CONTROL_PID=0 INVOCATION="" NEW_MAIN_PID="${T}/new_main_pid"
    cat >"${T}/bin/systemctl" <<'STUB'
#!/usr/bin/env bash
echo "systemctl $*" >>"${CALLS}"
case "$*" in
    "show -p MainPID "*) cat "${NEW_MAIN_PID}" 2>/dev/null || echo "${MAIN_PID}" ;;
    "show -p ControlPID "*) echo "${CONTROL_PID}" ;;
    "show -p InvocationID "*) echo "${INVOCATION}" ;;
    "start influxdb" | "restart influxdb") exec ${START} ;;
esac
STUB
    cat >"${T}/bin/journalctl" <<'STUB'
#!/usr/bin/env bash
echo "journalctl $*" >>"${CALLS}"
[[ "$*" == *"_SYSTEMD_INVOCATION_ID=${INVOCATION}"* ]] || exit 0
echo "Error: open influxd.bolt: permission denied"
for i in $(seq 1 600); do echo "InfluxDB API at http://127.0.0.1:8086/ready unavailable after ${i} attempts..."; done
STUB
    chmod +x "${T}/bin/systemctl" "${T}/bin/journalctl"
    WITH_OBSERVABILITY=1
}

teardown() {
    local pid
    while read -r pid; do kill "${pid}" 2>/dev/null || true; done <"${PIDS}"
}

# Everything that hung was started, and is gone.
_hung_and_ended() {
    local pid
    [ "$(wc -l <"${PIDS}")" -ge 1 ]
    while read -r pid; do
        for _ in {1..50}; do
            kill -0 "${pid}" 2>/dev/null || continue 2
            command sleep 0.1
        done
        echo "still running: ${pid}"
        return 1
    done <"${PIDS}"
}

@test "1246: the limits are 10 minutes for the start and 30 s for a CLI call" {
    grep -qx 'readonly INFLUX_START_LIMIT=600' "${INSTALL_SH}"
    grep -qx 'readonly INFLUX_CLI_LIMIT=30' "${INSTALL_SH}"
}

# A function does not stop timeout(1) from running the real systemctl.
@test "1246: every test file that runs phase_observability has a program for systemctl" {
    local file lines missing=""
    for file in "${BATS_TEST_DIRNAME}"/*.bats; do
        # Not in a comment, the name of a test, or a list of phases to stub.
        # Not in a pipe to grep -q: that ends sed early, which fails the pipe.
        lines=$(sed -E 's/(^|[[:space:]])#.*//; /^@test/d; /phase_observability/{/phase_[a-z]+.* phase_observability|phase_observability phase_/d}' "${file}")
        [[ "${lines}" == *phase_observability* ]] || continue
        echo "${file##*/} runs it"
        grep -q 'bin/systemctl"' "${file}" || missing+=" ${file##*/}"
    done
    echo "without one:${missing}"
    [ -z "${missing}" ]
}

@test "1246: an InfluxDB that never gets ready does not hold up the install, and it says so" {
    export START=hang INVOCATION=0123456789abcdef0123456789abcdef
    INFLUX_START_LIMIT=3
    SECONDS=0
    run phase_observability
    echo "${output}"
    [ "$status" -eq 0 ]
    [ "${SECONDS}" -lt 20 ]
    [[ "${output}" == *"influxdb was not ready after"* ]]
    # What influxd said, and not what its start script says every second.
    [[ "${output}" == *"open influxd.bolt: permission denied"* ]]
    [[ "${output}" != *" attempts..."* ]]
    [[ "${output}" == *"sudo systemctl restart influxdb"*"run this install again with --with-observability"* ]]
    if grep -E '^(_obs_setup_influx|_obs_provision_grafana|systemctl .*grafana)' "${CALLS}"; then return 1; fi
    _hung_and_ended
}

@test "1246: without that start's log the warning says how to read it" {
    export START=hang
    INFLUX_START_LIMIT=1
    run phase_observability
    [ "$status" -eq 0 ]
    [[ "${output}" == *"journalctl -u influxdb --no-pager | grep -v 'unavailable after'"* ]]
    if grep '^journalctl' "${CALLS}"; then return 1; fi
}

@test "1246: an InfluxDB that refuses to start is not called slow" {
    export START=false
    run phase_observability
    [ "$status" -eq 0 ]
    [[ "${output}" == *"failed to start influxdb"* ]]
    [[ "${output}" != *"was not ready after"* ]]
    if grep '^_obs_setup_influx' "${CALLS}"; then return 1; fi
}

@test "1246: an InfluxDB that gets ready within the limit is set up" {
    export START="sleep 0.3"
    run phase_observability
    [ "$status" -eq 0 ]
    grep -q '^_obs_setup_influx' "${CALLS}"
    grep -q '^_obs_provision_grafana' "${CALLS}"
}

# A process with the environment that systemd gave influxd, or its start script.
# Sets PID, and is ended with the others.
_influxd_with() {
    env "$@" sleep 30 3>&- &
    PID=$!
    echo "${PID}" >>"${PIDS}"
    # Until env has made way for sleep, its own environment is still there.
    until [[ "$(cat "/proc/${PID}/comm")" == sleep ]]; do command sleep 0.01; done
}

_started_with() { grep -oE '^systemctl (re)?start influxdb' "${CALLS}"; }

@test "1246: an InfluxDB that runs, or starts, with the drop-in is not started over" {
    _influxd_with INFLUXD_HTTP_BIND_ADDRESS=127.0.0.1:8086
    export MAIN_PID="${PID}"
    run phase_observability
    [ "$(_started_with)" = "systemctl start influxdb" ]
    grep -q '^_obs_setup_influx' "${CALLS}"
    # Still starting: only the start script runs, and the start takes too long.
    : >"${CALLS}"
    export MAIN_PID=0 CONTROL_PID="${PID}" START=hang
    INFLUX_START_LIMIT=1 run phase_observability
    [ "$(_started_with)" = "systemctl start influxdb" ]
    [[ "${output}" == *"influxdb was not ready after"*"the next one will not begin it again"* ]]
    kill -0 "${PID}"
    # And the next install finds it ready.
    : >"${CALLS}"
    export MAIN_PID="${PID}" CONTROL_PID=0 START=true
    run phase_observability
    [ "$(_started_with)" = "systemctl start influxdb" ]
    grep -q '^_obs_setup_influx' "${CALLS}"
}

@test "1246: an InfluxDB without the drop-in is restarted, so that :8086 does not stay open" {
    local setting
    for setting in A=b INFLUXD_HTTP_BIND_ADDRESS=:8086 INFLUXD_HTTP_BIND_ADDRESS=127.0.0.1:80860 XINFLUXD_HTTP_BIND_ADDRESS=127.0.0.1:8086; do
        echo "setting: ${setting}"
        _influxd_with "${setting}"
        : >"${CALLS}"
        export MAIN_PID="${PID}"
        run phase_observability
        [ "$(_started_with)" = "systemctl restart influxdb" ]
        : >"${CALLS}"
        export MAIN_PID=0 CONTROL_PID="${PID}"
        run phase_observability
        [ "$(_started_with)" = "systemctl restart influxdb" ]
        # Nor does a slow one hear that the next install leaves it alone.
        START=hang INFLUX_START_LIMIT=1 run phase_observability
        [[ "${output}" == *"was not ready after"*"The next install will start it over"*"/etc/default/influxdb2"* ]]
        [[ "${output}" != *"will not begin it again"* ]]
        CONTROL_PID=0
    done
}

@test "1246: an InfluxDB that got the drop-in with this restart is left alone by the next install" {
    _influxd_with A=b
    export MAIN_PID="${PID}"
    _influxd_with INFLUXD_HTTP_BIND_ADDRESS=127.0.0.1:8086
    printf '%s\n' '#!/usr/bin/env bash' "echo ${PID} >'${NEW_MAIN_PID}'" 'exec hang' >"${T}/bin/restarted"
    chmod +x "${T}/bin/restarted"
    export START=restarted
    INFLUX_START_LIMIT=3
    run phase_observability
    [ "$(_started_with)" = "systemctl restart influxdb" ]
    [[ "${output}" == *"was not ready after"*"the next one will not begin it again"* ]]
}

@test "1246: an InfluxDB whose environment cannot be read is restarted" {
    local pid
    # Not running, no such process, and no answer from systemctl.
    for pid in 0 999999999 ""; do
        : >"${CALLS}"
        export MAIN_PID="${pid}"
        run phase_observability
        [ "$(_started_with)" = "systemctl restart influxdb" ]
    done
}

@test "1246: an InfluxDB from before this run's package install is restarted" {
    _influxd_with INFLUXD_HTTP_BIND_ADDRESS=127.0.0.1:8086
    export MAIN_PID="${PID}"
    dpkg() { return 1; }
    run phase_observability
    [ "$(_started_with)" = "systemctl restart influxdb" ]
}

@test "1246: each request to Grafana's health page has a limit" {
    curl() { echo "curl $*" >>"${CALLS}"; [[ "$*" != *:3000/api/health* ]]; }
    run phase_observability
    [ "$status" -eq 0 ]
    [[ "${output}" == *"grafana health check timed out"* ]]
    [ "$(grep -c ':3000/api/health' "${CALLS}")" -eq 15 ]
    [ "$(grep -c -- '--max-time 5 .*:3000/api/health' "${CALLS}")" -eq 15 ]
}

# influx as a program that hangs at the call HANG_AT, counted from 1.
_influx_hangs_at() {
    export HANG_AT="$1" COUNT="${T}/count"
    echo 0 >"${COUNT}"
    cat >"${T}/bin/influx" <<'STUB'
#!/usr/bin/env bash
n=$(($(cat "${COUNT}") + 1))
echo "${n}" >"${COUNT}"
[[ "${n}" -ne "${HANG_AT}" ]] || exec hang
case "$1 $2" in
    "bucket list") printf 'b0cket1d\tanolis\n' ;;
    "auth create") printf '{\n\t"token": "fake"\n}\n' ;;
esac
STUB
    chmod +x "${T}/bin/influx"
}

@test "1246: an influx CLI call that hangs ends, when tokens are minted from the CLI config" {
    : >"${INFLUX_CLI_CONFIG}"
    INFLUX_CLI_LIMIT=3
    local at
    for at in 1 2 3; do
        : >"${PIDS}"
        _influx_hangs_at "${at}"
        SECONDS=0
        run _obs_mint_from_cli_config
        [ "$status" -ne 0 ]
        [ "${SECONDS}" -lt 20 ]
        [ ! -e "${OBSERVABILITY_ENV_FILE}" ]
        _hung_and_ended
    done
}

@test "1246: an influx CLI call that hangs ends, after a fresh setup" {
    # The function itself, which setup() replaced.
    source <(sed -n '/^_obs_setup_influx() {/,/^}/p' "${INSTALL_SH}")
    curl() { [[ "$*" != *"@- "* ]] || { cat >/dev/null; return 0; }; [[ "$*" != */api/v2/setup ]] || echo '{"allowed":true}'; }
    INFLUX_CLI_LIMIT=3
    install() { command install -m 600 /dev/null "${!#}"; }
    chown() { :; }
    local at
    for at in 1 2 3; do
        : >"${PIDS}"
        rm -f "${INFLUX_CLI_CONFIG}"
        _influx_hangs_at "${at}"
        SECONDS=0
        run _obs_setup_influx
        [ "$status" -ne 0 ]
        [ "${SECONDS}" -lt 20 ]
        [[ "${output}" == *"took longer than 3 s and was ended"* ]]
        [ ! -e "${OBSERVABILITY_ENV_FILE}" ]
        _hung_and_ended
    done
}

@test "1246: a CLI call that ignores the end of its limit is killed" {
    printf '%s\n' '#!/usr/bin/env bash' "trap '' TERM" 'exec hang' >"${T}/bin/influx"
    chmod +x "${T}/bin/influx"
    INFLUX_CLI_LIMIT=3
    SECONDS=0
    run _obs_influx bucket list
    [ "$status" -eq 137 ]
    [ "${SECONDS}" -lt 20 ]
    [[ "${output}" == *"took longer than 3 s and was ended"* ]]
    _hung_and_ended
}

@test "1246: a command that the kernel killed is not said to have taken too long" {
    printf '%s\n' '#!/usr/bin/env bash' 'kill -KILL $$' >"${T}/bin/influx"
    cp "${T}/bin/influx" "${T}/bin/killed"
    chmod +x "${T}/bin/influx" "${T}/bin/killed"
    # As late in an install: only the time since the command began counts.
    SECONDS=1000
    run _obs_influx bucket list
    [ "$status" -eq 137 ]
    [[ "${output}" != *"took longer"* ]]
    export START=killed
    SECONDS=1000
    run phase_observability
    [[ "${output}" == *"failed to start influxdb"* ]]
    [[ "${output}" != *"was not ready after"* ]]
}

@test "1246: a CLI call gets the token in its environment, and nothing else does" {
    cat >"${T}/bin/influx" <<'STUB'
#!/usr/bin/env bash
echo "token=${INFLUX_TOKEN:-none} args=$*"
exit 3
STUB
    chmod +x "${T}/bin/influx"
    local rc=0 out
    out=$(INFLUX_TOKEN=fake-token _obs_influx bucket list) || rc=$?
    [ "${rc}" -eq 3 ]
    [ "${out}" = "token=fake-token args=bucket list" ]
    INFLUX_TOKEN=fake-token _obs_influx bucket list >/dev/null || true
    [ -z "${INFLUX_TOKEN:-}" ]
    if env | grep fake-token; then return 1; fi
}

# Runs $3 as an installer of its own, sends it signal $1 once the command
# hangs, to its process "group" as a terminal does or to its "pid" alone ($2),
# and waits for it to end.
_signalled() {
    : >"${PIDS}"
    printf '%s\n' '#!/usr/bin/env bash' "source '${T}/install.sh'" "$3" 'echo CONTINUED' >"${T}/run.sh"
    env --default-signal setsid bash "${T}/run.sh" >"${T}/out" 2>&1 3>&- &
    local pid=$!
    until [[ -s "${PIDS}" ]]; do command sleep 0.05; done
    [[ "$2" == pid ]] || pid="-${pid}"
    kill -s "$1" -- "${pid}"
    wait "${pid#-}" || true
    cat "${T}/out"
    if grep CONTINUED "${T}/out"; then return 1; fi
}

@test "1246: a signal that ends the install ends the command it waits for" {
    sed -E "s|^readonly INFLUX_CLI_LIMIT=.*|readonly INFLUX_CLI_LIMIT=\${CLI_LIMIT:-30}|" "${INSTALL_SH}" >"${T}/install.sh"
    ln -s hang "${T}/bin/influx"
    local signal command
    for signal in INT TERM HUP; do
        for command in '_obs_influx bucket list' \
            'x=$(INFLUX_TOKEN=q _obs_influx bucket list | cat)' \
            'WITH_OBSERVABILITY=1; dpkg() { :; }; curl() { :; }; _obs_apt_repos() { :; }; _obs_write_influx_dropin() { :; }; phase_observability'; do
            echo "${signal}: ${command}"
            START=hang _signalled "${signal}" group "${command}"
            _hung_and_ended
        done
    done
    # One sent to the installer alone does not reach the command: its limit ends it.
    export CLI_LIMIT=2
    _signalled TERM pid '_obs_influx bucket list'
    _hung_and_ended
}
