#!/usr/bin/env bats
# #1241: install.sh asks InfluxDB whether it can be set up. A request that
# failed, or an answer that is neither yes nor no, counted as "already set up",
# so a fresh InfluxDB got no bucket and no tokens.
#
# curl and influx are stub programs. Each question to /api/v2/setup takes the
# next line of ANSWERS, and the last line repeats. A line is a body that curl
# prints with exit status 0, or one of:
#   exit:N  curl fails with status N, as -f does with 22 on an HTTP error
#   cut:B   curl prints the body B and fails, as when the connection breaks
#   hang    InfluxDB accepts the request and never answers
# The first SETUP_FAILS setup requests end with a closed connection (status 52).
# BODIES has what each one sent.
# WAITED adds up the seconds the run would have spent in hangs and sleeps.

INSTALL_SH="${BATS_TEST_DIRNAME}/../../tools/install.sh"
YES='{"allowed":true}'
NO='{"allowed":false}'

setup() {
    export ANOLIS_INSTALL_SH_NO_MAIN=1
    T="${BATS_TEST_TMPDIR}"
    ETC="${T}/etc/anolis"
    mkdir -p "${ETC}" "${T}/bin"
    # shellcheck disable=SC1090
    source <(sed -E \
        -e "s|^readonly ([A-Z_]+)=\"/etc/anolis/|readonly \\1=\"${ETC}/|" \
        -e "s|^readonly INFLUX_DROPIN_DIR=.*|readonly INFLUX_DROPIN_DIR=\"${T}/influxdb.service.d\"|" \
        -e "s|^readonly INFLUX_CLI_CONFIG=.*|readonly INFLUX_CLI_CONFIG=\"${T}/root/.influxdbv2/configs\"|" \
        -e "s|^readonly GRAFANA_DB=.*|readonly GRAFANA_DB=\"${T}/no-grafana.db\"|" \
        "${INSTALL_SH}")
    set +u
    [[ "${OBSERVABILITY_ENV_FILE}" == "${ETC}/observability.env" ]]
    [[ "${GRAFANA_ENV_FILE}" == "${ETC}/observability-grafana.env" ]]
    [[ "${RUNTIME_ENV_FILE}" == "${ETC}/runtime.env" ]]
    [[ "${TELEMETRY_ENV_FILE}" == "${ETC}/telemetry-export.env" ]]
    [[ "${INFLUX_CLI_CONFIG}" == "${T}/"* && "${INFLUX_DROPIN_DIR}" == "${T}/"* && "${GRAFANA_DB}" == "${T}/"* ]]

    export CALLS="${T}/calls.log" ANSWERS="${T}/answers" WAITED="${T}/waited" BODIES="${T}/bodies" HEALTH=ok SETUP_FAILS=0
    : >"${CALLS}"
    : >"${WAITED}"
    cat >"${T}/bin/curl" <<'STUB'
#!/usr/bin/env bash
hang() {
    local i
    for ((i = 1; i <= $#; i++)); do
        [[ "${!i}" == --max-time ]] && { i=$((i + 1)); echo "${!i}" >>"${WAITED}"; exit 28; }
    done
    echo "forever" >>"${WAITED}"
    exit 28
}
case "$*" in
    */health) echo health >>"${CALLS}"; [[ "${HEALTH}" == hang ]] && hang "$@"; exit 0 ;;
    *@-*/api/v2/setup*) cat >>"${BODIES}"; echo setup >>"${CALLS}"
        [[ "$(grep -cx setup "${CALLS}")" -gt "${SETUP_FAILS}" ]] || exit 52 ;;
    */api/v2/me) cat >/dev/null; printf 200 ;;
    */api/v2/setup)
        echo question >>"${CALLS}"
        answer="$(head -n 1 "${ANSWERS}")"
        [[ "$(wc -l <"${ANSWERS}")" -le 1 ]] || { tail -n +2 "${ANSWERS}" >"${ANSWERS}.new" && mv "${ANSWERS}.new" "${ANSWERS}"; }
        case "${answer}" in
            exit:*) exit "${answer#exit:}" ;;
            cut:*) printf '%s' "${answer#cut:}"; exit 18 ;;
            hang) hang "$@" ;;
            *) printf '%b' "${answer}" ;;
        esac ;;
esac
STUB
    cat >"${T}/bin/influx" <<'STUB'
#!/usr/bin/env bash
echo "influx $1 $2" >>"${CALLS}"
case "$1 $2" in
    "bucket list") printf 'b0cket1d\tanolis\t720h0m0s\n' ;;
    "auth create")
        [[ "$*" == *--write-bucket* ]] && t=fake-minted-write || t=fake-minted-read
        printf '{\n\t"token": "%s"\n}\n' "${t}" ;;
esac
STUB
    chmod +x "${T}/bin/curl" "${T}/bin/influx"
    PATH="${T}/bin:${PATH}"

    sleep() { echo "$1" >>"${WAITED}"; }
    # Drops the owner, so it runs unprivileged.
    install() {
        local args=()
        while (($#)); do
            case "$1" in
                -o | -g) shift ;;
                *) args+=("$1") ;;
            esac
            shift
        done
        command install "${args[@]}"
    }
    # What phase_observability does to the host around the InfluxDB setup.
    printf '#!/bin/sh\necho "systemctl $*" >>"${CALLS}"\n' >"${T}/bin/systemctl"
    chmod +x "${T}/bin/systemctl"
    apt-get() { return 1; }
    dpkg() { return 0; }
    _obs_apt_repos() { return 0; }
    _obs_provision_grafana() { echo "provision grafana" >>"${CALLS}"; }

    WITH_OBSERVABILITY=1
    _OBS_GRAFANA_PW=fake-grafana-pw
    printf 'ANOLIS_API_TOKEN=x\n' >"${RUNTIME_ENV_FILE}"
    printf 'ANOLIS_EXPORT_INFLUX_TOKEN=\n' >"${TELEMETRY_ENV_FILE}"
}

teardown() {
    unset -f sleep install apt-get dpkg
}

_answers() { printf '%s\n' "$@" >"${ANSWERS}"; }
_count() { grep -cx -- "$1" "${CALLS}" || true; }

_is_set_up() {
    [ "$(_count setup)" -eq 1 ]
    grep -qx 'INFLUXDB_TOKEN=fake-minted-write' "${RUNTIME_ENV_FILE}"
    grep -qx 'ANOLIS_EXPORT_INFLUX_TOKEN=fake-minted-read' "${TELEMETRY_ENV_FILE}"
    grep -qx 'INFLUX_TOKEN=fake-minted-read' "${GRAFANA_ENV_FILE}"
    grep -qx 'INFLUXDB_WRITE_TOKEN=fake-minted-write' "${OBSERVABILITY_ENV_FILE}"
}

# Neither set up nor taken for set up, and nothing written.
_is_untouched() {
    [ "$(_count setup)" -eq 0 ]
    if grep '^influx ' "${CALLS}"; then return 1; fi
    [ ! -e "${OBSERVABILITY_ENV_FILE}" ]
    [ ! -e "${GRAFANA_ENV_FILE}" ]
    [ ! -e "${INFLUX_CLI_CONFIG}" ]
    [ "$(cat "${RUNTIME_ENV_FILE}")" = 'ANOLIS_API_TOKEN=x' ]
    [ "$(cat "${TELEMETRY_ENV_FILE}")" = 'ANOLIS_EXPORT_INFLUX_TOKEN=' ]
}

@test "1241: a first question that fails, then a yes, ends in a complete setup" {
    local first
    for first in exit:22 exit:7 exit:52 hang ""; do
        echo "first answer: '${first}'"
        : >"${CALLS}"
        rm -rf "${T}/root"
        printf 'ANOLIS_API_TOKEN=x\n' >"${RUNTIME_ENV_FILE}"
        printf 'ANOLIS_EXPORT_INFLUX_TOKEN=\n' >"${TELEMETRY_ENV_FILE}"
        _answers "${first}" "${YES}"
        run _obs_setup_influx
        echo "${output}"
        [ "$status" -eq 0 ]
        [ "$(_count question)" -eq 2 ]
        [[ "${output}" != *"already set up"* ]]
        _is_set_up
    done
}

@test "1241: a yes on the last of the ten questions still sets InfluxDB up" {
    _answers exit:22 exit:22 exit:22 exit:22 exit:22 exit:22 exit:22 exit:22 exit:22 "${YES}"
    run _obs_setup_influx
    [ "$status" -eq 0 ]
    _is_set_up
}

@test "1241: an InfluxDB that says it is set up is left alone, also after a failed question" {
    printf 'INFLUXDB_WRITE_TOKEN=w\nINFLUXDB_READ_TOKEN=r\nGRAFANA_ADMIN_PASSWORD=p\n' >"${OBSERVABILITY_ENV_FILE}"
    cp "${OBSERVABILITY_ENV_FILE}" "${T}/before"
    local first
    for first in "${NO}" exit:22 hang; do
        : >"${CALLS}"
        _answers "${first}" "${NO}"
        run _obs_setup_influx
        [ "$status" -eq 0 ]
        [[ "${output}" == *"already set up"* ]]
        [ "$(_count setup)" -eq 0 ]
        if grep '^influx ' "${CALLS}"; then return 1; fi
        cmp "${OBSERVABILITY_ENV_FILE}" "${T}/before"
    done
}

@test "1241: the spacing of the answer does not matter" {
    local body
    for body in '{"allowed":false}' '{"allowed": false}' '{\n\t"allowed": false\n}\n' '{ "allowed" :\r\n false }'; do
        _answers "${body}"
        run _obs_setup_influx
        [[ "${output}" == *"already set up"* ]]
    done
    _is_untouched
    _answers '{\n\t"allowed" : true\n}\n'
    run _obs_setup_influx
    [ "$status" -eq 0 ]
    _is_set_up
}

@test "1241: an answer that is neither a yes nor a no is not taken for one" {
    local body
    for body in "" '{}' '{"allowed":null}' '{"allowed":"true"}' '{"allowed":truely}' \
        '{"code":"internal error","message":"no \\"allowed\\": false here"}' \
        '{"error":{"allowed":false}}' '{"allowed":true,"allowed":false}' \
        '<html>"allowed": true</html>' '<html>"allowed": false</html>' \
        "cut:${YES}" "cut:${NO}" 'cut:{"allowed":'; do
        echo "answer: ${body}"
        : >"${CALLS}"
        _answers "${body}"
        run _obs_setup_influx
        echo "${output}"
        [ "$status" -eq 1 ]
        [ "$(_count question)" -eq 10 ]
        [[ "${output}" != *"already set up —"* ]]
        if [[ "${body}" == cut:* ]]; then
            [[ "${output}" == *"did not say whether it is already set up (last try: curl exit status 18)"* ]]
        else
            [[ "${output}" == *"did not say whether it is already set up (last try: an answer that is neither yes nor no)"* ]]
        fi
        _is_untouched
    done
}

@test "1241: the wait for a yes or no is bounded, also when every request hangs" {
    _answers hang
    HEALTH=hang
    run _obs_setup_influx
    [ "$status" -eq 1 ]
    # An install does not restart a running InfluxDB, so it says how to.
    [[ "${output}" == *"did not come up"*"journalctl -u influxdb"*"sudo systemctl restart influxdb"*"run this install again with --with-observability"* ]]
    if grep forever "${WAITED}"; then return 1; fi
    [ "$(awk '{ s += $1 } END { print s }' "${WAITED}")" -eq 103 ]

    : >"${WAITED}"
    HEALTH=ok
    run _obs_setup_influx
    [ "$status" -eq 1 ]
    [[ "${output}" == *"curl exit status 28"* ]]
    if grep forever "${WAITED}"; then return 1; fi
    [ "$(awk '{ s += $1 } END { print s }' "${WAITED}")" -eq 68 ]
}

@test "1241: without a yes or no the install goes on and says so, and the next one finishes the step" {
    ARCH=arm64
    hostname() { echo pi-test; }
    PREFIX="${T}/prefix"
    _answers exit:22
    # With set -u, as the script runs: the summary reads what this run never set.
    (set -u; phase_observability; phase_summary) >"${T}/first" 2>&1 || { cat "${T}/first"; return 1; }
    cat "${T}/first"
    _is_untouched
    [ "$(_count "provision grafana")" -eq 0 ]
    grep -qF "run this install again with --with-observability" "${T}/first"
    grep -qF "the observability step did not finish" "${T}/first"
    if grep -F "bucket anolis" "${T}/first"; then return 1; fi

    # On the files the first run left.
    _answers "${YES}"
    phase_observability >"${T}/second" 2>&1
    phase_summary >>"${T}/second" 2>&1
    cat "${T}/second"
    _is_set_up
    [ "$(_count "provision grafana")" -eq 1 ]
    [ "$(_count "systemctl restart grafana-server")" -eq 1 ]
    grep -qF "InfluxDB:  ${INFLUX_HOST} (org anolis, bucket anolis" "${T}/second"
    if grep -F "did not finish" "${T}/second"; then return 1; fi
}

@test "1241: the next install also gives a kept InfluxDB its tokens back" {
    printf 'INFLUXDB_WRITE_TOKEN=w\nINFLUXDB_READ_TOKEN=r\nGRAFANA_ADMIN_PASSWORD=p\n' >"${OBSERVABILITY_ENV_FILE}"
    _answers hang
    phase_observability
    [ "$(cat "${RUNTIME_ENV_FILE}")" = 'ANOLIS_API_TOKEN=x' ]
    _answers "${NO}"
    phase_observability
    [ "$(_count setup)" -eq 0 ]
    grep -qx 'INFLUXDB_TOKEN=w' "${RUNTIME_ENV_FILE}"
    grep -qx 'INFLUX_TOKEN=r' "${GRAFANA_ENV_FILE}"
}

@test "1241: a setup that failed but was carried out counts, with the token it sent" {
    SETUP_FAILS=2
    # Yes; then after the first setup request no answer, and after the second a no.
    _answers "${YES}" hang "${NO}"
    run _obs_setup_influx
    echo "${output}"
    [ "$status" -eq 0 ]
    [[ "${output}" != *"already set up"* ]]
    [ "$(_count setup)" -eq 2 ]
    local token
    token="$(sed -n 's/^INFLUXDB_ADMIN_TOKEN=//p' "${OBSERVABILITY_ENV_FILE}")"
    [ "${#token}" -ge 8 ]
    [ "$(grep -cF "\"token\":\"${token}\"" "${BODIES}")" -eq 2 ]
    grep -qF "token = \"${token}\"" "${INFLUX_CLI_CONFIG}"
    grep -qx 'INFLUXDB_TOKEN=fake-minted-write' "${RUNTIME_ENV_FILE}"
}

@test "1241: a setup that failed and can still be made is made again" {
    SETUP_FAILS=1
    _answers "${YES}"
    run _obs_setup_influx
    [ "$status" -eq 0 ]
    [ "$(_count setup)" -eq 2 ]
    [ "$(_count question)" -eq 2 ]
    grep -qx 'INFLUXDB_TOKEN=fake-minted-write' "${RUNTIME_ENV_FILE}"
}

@test "1241: a check after a failed setup that hangs does not hold up the install" {
    SETUP_FAILS=10
    _answers "${YES}" hang
    run _obs_setup_influx
    [ "$status" -eq 1 ]
    [[ "${output}" == *"influxdb setup failed after retries"* ]]
    [ "$(_count setup)" -eq 10 ]
    if grep forever "${WAITED}"; then return 1; fi
    [ "$(awk '{ s += $1 } END { print s }' "${WAITED}")" -eq 70 ]
    [ ! -e "${INFLUX_CLI_CONFIG}" ]
}

@test "1241: the summary has the InfluxDB line when only Grafana failed" {
    ARCH=arm64
    hostname() { echo pi-test; }
    PREFIX="${T}/prefix"
    _obs_provision_grafana() { return 1; }
    _answers "${YES}"
    (set -u; phase_observability; phase_summary) >"${T}/out" 2>&1 || { cat "${T}/out"; return 1; }
    cat "${T}/out"
    grep -qF "grafana provisioning failed" "${T}/out"
    grep -qF "the observability step did not finish" "${T}/out"
    grep -qF "InfluxDB:  ${INFLUX_HOST} (org anolis, bucket anolis" "${T}/out"
}
