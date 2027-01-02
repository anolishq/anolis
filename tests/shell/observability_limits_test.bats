#!/usr/bin/env bats
# #1246: waits in the observability step that had no limit. An InfluxDB that
# never gets ready, or a service that takes a request and never answers, held up
# the install for good.
#
# The limits are cut to 1 s here. What hangs is a real process that would run
# for 30 s, and that writes its pid, so a test also sees whether it was ended.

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
        -e "s|^readonly (INFLUX_START_LIMIT\|INFLUX_CLI_LIMIT)=.*|readonly \\1=1|" \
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
    systemctl() {
        echo "systemctl $*" >>"${CALLS}"
        [[ "$*" == "restart influxdb" ]] || return 0
        # exec: in the place of the function, as the real systemctl would be.
        [[ "${RESTART:-}" != hang ]] || exec hang
        "${RESTART:-true}"
    }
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
        for _ in 1 2 3 4 5 6 7 8 9 10; do
            kill -0 "${pid}" 2>/dev/null || continue 2
            command sleep 0.1
        done
        echo "still running: ${pid}"
        return 1
    done <"${PIDS}"
}

@test "1246: a command within its limit keeps its output, its status and its environment" {
    say() { echo "out ${WHO}"; echo "err" >&2; return 3; }
    WHO=me run _with_limit 10 say
    [ "$status" -eq 3 ]
    [[ "${output}" == *"out me"* && "${output}" == *"err"* ]]
    [ "$(WHO=me _with_limit 10 say 2>/dev/null)" = "out me" ]
    run _with_limit 10 true
    [ "$status" -eq 0 ]
    [ -z "${output}" ]
}

@test "1246: a command over its limit is ended, with status 124" {
    SECONDS=0
    run _with_limit 1 hang
    [ "$status" -eq 124 ]
    [ "${SECONDS}" -lt 10 ]
    _hung_and_ended
}

@test "1246: an InfluxDB that never gets ready does not hold up the install, and it says so" {
    RESTART=hang
    SECONDS=0
    run phase_observability
    echo "${output}"
    [ "$status" -eq 0 ]
    [ "${SECONDS}" -lt 10 ]
    [[ "${output}" == *"influxdb was not ready after"* ]]
    [[ "${output}" == *"journalctl -u influxdb"* ]]
    [[ "${output}" == *"run this install again with --with-observability"* ]]
    if grep -E '^(_obs_setup_influx|_obs_provision_grafana|systemctl .*grafana)' "${CALLS}"; then return 1; fi
    _hung_and_ended
}

@test "1246: an InfluxDB that refuses to start is not called slow" {
    RESTART=false
    run phase_observability
    [ "$status" -eq 0 ]
    [[ "${output}" == *"failed to start influxdb"* ]]
    [[ "${output}" != *"was not ready after"* ]]
    if grep '^_obs_setup_influx' "${CALLS}"; then return 1; fi
}

@test "1246: an InfluxDB that gets ready within the limit is set up" {
    slow() { command sleep 0.3; }
    RESTART=slow
    run phase_observability
    [ "$status" -eq 0 ]
    grep -q '^_obs_setup_influx' "${CALLS}"
    grep -q '^_obs_provision_grafana' "${CALLS}"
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
    local at
    for at in 1 2 3; do
        : >"${PIDS}"
        _influx_hangs_at "${at}"
        SECONDS=0
        run _obs_mint_from_cli_config
        [ "$status" -ne 0 ]
        [ "${SECONDS}" -lt 10 ]
        [ ! -e "${OBSERVABILITY_ENV_FILE}" ]
        _hung_and_ended
    done
}

@test "1246: an influx CLI call that hangs ends, after a fresh setup" {
    # The function itself, which setup() replaced.
    source <(sed -n '/^_obs_setup_influx() {/,/^}/p' "${INSTALL_SH}")
    curl() { [[ "$*" != *"@- "* ]] || { cat >/dev/null; return 0; }; [[ "$*" != */api/v2/setup ]] || echo '{"allowed":true}'; }
    local at
    for at in 1 2 3; do
        : >"${PIDS}"
        rm -f "${INFLUX_CLI_CONFIG}"
        _influx_hangs_at "${at}"
        SECONDS=0
        run _obs_setup_influx
        [ "$status" -ne 0 ]
        [ "${SECONDS}" -lt 10 ]
        [ ! -e "${OBSERVABILITY_ENV_FILE}" ]
        _hung_and_ended
    done
}
