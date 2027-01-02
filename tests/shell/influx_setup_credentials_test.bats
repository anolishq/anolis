#!/usr/bin/env bats
# #1246: InfluxDB can carry out a setup request that was cut off, and it says
# that it is set up as soon as the user exists, before the admin token works.
# So install.sh saves the admin credentials before it sends the request, and
# the next install goes on with them.
#
# curl is a stub for an InfluxDB with a state: ${IDB}/user exists once it says
# that it is set up, and ${IDB}/token holds the admin token that it accepts,
# after ${IDB}/refusals more checks that it refuses. Each setup request takes
# the next line of POSTS, and the last line repeats:
#   ok     carried out, with a reply
#   lost   carried out, but the connection ends without one
#   late   times out, and the token works only after REFUSALS more checks
#   half   times out with the user made, and the token never works
#   hang   times out, and nothing happened
#   refuse answered with an error
# WAITED adds up the seconds of every hang and sleep, and SECONDS follows it.

INSTALL_SH="${BATS_TEST_DIRNAME}/../../tools/install.sh"

setup() {
    export ANOLIS_INSTALL_SH_NO_MAIN=1
    T="${BATS_TEST_TMPDIR}"
    ETC="${T}/etc/anolis"
    export IDB="${T}/influxdb"
    mkdir -p "${ETC}" "${T}/bin" "${IDB}"
    # shellcheck disable=SC1090
    source <(sed -E \
        -e "s|^readonly ([A-Z_]+)=\"/etc/anolis/|readonly \\1=\"${ETC}/|" \
        -e "s|^readonly INFLUX_CLI_CONFIG=.*|readonly INFLUX_CLI_CONFIG=\"${T}/root/.influxdbv2/configs\"|" \
        -e "s|^readonly GRAFANA_DB=.*|readonly GRAFANA_DB=\"${T}/no-grafana.db\"|" \
        "${INSTALL_SH}")
    set +u
    [[ "${INFLUX_SETUP_FILE}" == "${ETC}/"* && "${OBSERVABILITY_ENV_FILE}" == "${ETC}/"* ]]
    [[ "${GRAFANA_ENV_FILE}" == "${ETC}/"* && "${RUNTIME_ENV_FILE}" == "${ETC}/"* && "${TELEMETRY_ENV_FILE}" == "${ETC}/"* ]]
    [[ "${INFLUX_CLI_CONFIG}" == "${T}/"* && "${GRAFANA_DB}" == "${T}/"* ]]

    export CALLS="${T}/calls.log" ARGV="${T}/argv.log" BODIES="${T}/bodies" POSTS="${T}/posts" WAITED="${T}/waited"
    export SAVED="${INFLUX_SETUP_FILE}" REFUSALS=3 ME=ok INFLUX_FAILS=0
    : >"${CALLS}"
    : >"${ARGV}"
    : >"${BODIES}"
    : >"${WAITED}"
    cat >"${T}/bin/curl" <<'STUB'
#!/usr/bin/env bash
printf 'curl %s\n' "$*" >>"${ARGV}"
in=""
[[ " $* " != *" @- "* ]] || in="$(cat)"
hang() {
    local i
    for ((i = 1; i <= $#; i++)); do
        [[ "${!i}" == --max-time ]] && { i=$((i + 1)); echo "${!i}" >>"${WAITED}"; exit 28; }
    done
    echo forever >>"${WAITED}"
    exit 28
}
carry_out() { touch "${IDB}/user"; echo "$1" >"${IDB}/refusals"; jq -r .token <<<"${in}" >"${IDB}/token"; }
case "$*" in
    */health) ;;
    */api/v2/me*)
        echo me >>"${CALLS}"
        [[ "${ME}" != hang ]] || { printf 000; hang "$@"; }
        left="$(cat "${IDB}/refusals" 2>/dev/null || echo 0)"
        [[ "${left}" -le 0 ]] || echo $((left - 1)) >"${IDB}/refusals"
        if [[ "${left}" -le 0 && -s "${IDB}/token" && "${in}" == "Authorization: Token $(cat "${IDB}/token")" ]]; then
            printf 200
        else
            printf 401
        fi ;;
    */api/v2/setup*)
        if [[ -z "${in}" ]]; then
            [[ -e "${IDB}/user" ]] && echo '{"allowed":false}' || echo '{"allowed":true}'
            exit 0
        fi
        post="$(head -n 1 "${POSTS}")"
        [[ "$(wc -l <"${POSTS}")" -le 1 ]] || { tail -n +2 "${POSTS}" >"${POSTS}.new" && mv "${POSTS}.new" "${POSTS}"; }
        echo "post saved=$(stat -c %a "${SAVED}" 2>/dev/null)" >>"${CALLS}"
        printf '%s\n' "${in}" >>"${BODIES}"
        case "${post}" in
            ok) carry_out 0; echo '{}' ;;
            lost) carry_out 0; exit 52 ;;
            late) carry_out "${REFUSALS}"; hang "$@" ;;
            half) touch "${IDB}/user"; hang "$@" ;;
            hang) hang "$@" ;;
            refuse) printf '{"message":"bad request: %s"}\n' "${in}"; exit 22 ;;
        esac ;;
esac
exit 0
STUB
    cat >"${T}/bin/influx" <<'STUB'
#!/usr/bin/env bash
printf 'influx %s\n' "$*" >>"${ARGV}"
echo "influx $1" >>"${CALLS}"
[[ "${INFLUX_FAILS}" -eq 0 ]] || exit 1
token="${INFLUX_TOKEN:-$(sed -n 's/^  token = "\(.*\)"$/\1/p' "${CLI_CONFIG}" 2>/dev/null)}"
[[ -n "${token}" && "${token}" == "$(cat "${IDB}/token" 2>/dev/null)" ]] || { echo "Error: unauthorized" >&2; exit 1; }
case "$1 $2" in
    "bucket list") printf 'b0cket1d\tanolis\t720h0m0s\n' ;;
    "auth create")
        [[ "$*" == *--write-bucket* ]] && t=fake-minted-write || t=fake-minted-read
        printf '{\n\t"token": "%s"\n}\n' "${t}" ;;
esac
STUB
    chmod +x "${T}/bin/curl" "${T}/bin/influx"
    export CLI_CONFIG="${INFLUX_CLI_CONFIG}"
    PATH="${T}/bin:${PATH}"

    sleep() { echo "$1" >>"${WAITED}"; SECONDS=$(_waited); }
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
    _OBS_GRAFANA_PW=fake-grafana-pw
    printf 'ANOLIS_API_TOKEN=x\n' >"${RUNTIME_ENV_FILE}"
    printf 'ANOLIS_EXPORT_INFLUX_TOKEN=\n' >"${TELEMETRY_ENV_FILE}"
}

teardown() {
    # No run of any test put a secret in an argument.
    local secret
    while read -r secret; do
        if grep -qF -- "${secret}" "${ARGV}"; then echo "a secret is in the arguments"; return 1; fi
    done < <(jq -r '.password, .token' "${BODIES}")
}

_waited() { awk '{ s += $1 } END { print s + 0 }' "${WAITED}"; }
_posts() { printf '%s\n' "$@" >"${POSTS}"; }
_count() { grep -c "^$1" "${CALLS}" || true; }

_install() {
    SECONDS=0
    : >"${WAITED}"
    run _obs_setup_influx
    echo "${output}"
    # Nor did it print one.
    local secret
    while read -r secret; do
        [[ "${output}" != *"${secret}"* ]] || return 1
    done < <(jq -r '.password, .token' "${BODIES}")
    if grep forever "${WAITED}"; then return 1; fi
}

# Set up with the credentials that InfluxDB has, and nothing left over.
_is_finished() {
    [ "$status" -eq 0 ]
    grep -qxF "INFLUXDB_ADMIN_TOKEN=$(cat "${IDB}/token")" "${OBSERVABILITY_ENV_FILE}"
    grep -qxF "INFLUXDB_ADMIN_PASSWORD=$(tail -n 1 "${BODIES}" | jq -r .password)" "${OBSERVABILITY_ENV_FILE}"
    grep -qF "token = \"$(cat "${IDB}/token")\"" "${INFLUX_CLI_CONFIG}"
    grep -qx 'INFLUXDB_TOKEN=fake-minted-write' "${RUNTIME_ENV_FILE}"
    grep -qx 'ANOLIS_EXPORT_INFLUX_TOKEN=fake-minted-read' "${TELEMETRY_ENV_FILE}"
    grep -qx 'INFLUX_TOKEN=fake-minted-read' "${GRAFANA_ENV_FILE}"
    [ ! -e "${INFLUX_SETUP_FILE}" ]
}

# Stopped, with the credentials it sent kept for the next install.
_is_kept() {
    [ "$status" -ne 0 ]
    [ "$(stat -c %a "${INFLUX_SETUP_FILE}")" = 600 ]
    grep -qxF "INFLUXDB_ADMIN_TOKEN=$(tail -n 1 "${BODIES}" | jq -r .token)" "${INFLUX_SETUP_FILE}"
    grep -qxF "INFLUXDB_ADMIN_PASSWORD=$(tail -n 1 "${BODIES}" | jq -r .password)" "${INFLUX_SETUP_FILE}"
    [[ "${output}" == *"${INFLUX_SETUP_FILE}"* ]]
    [ ! -e "${OBSERVABILITY_ENV_FILE}" ]
    [ ! -e "${GRAFANA_ENV_FILE}" ]
    [ ! -e "${INFLUX_CLI_CONFIG}" ]
    [ "$(cat "${RUNTIME_ENV_FILE}")" = 'ANOLIS_API_TOKEN=x' ]
}

_sent_tokens() { jq -r .token "${BODIES}" | sort -u | wc -l; }

@test "1246: the credentials are saved, for root only, before the setup request is sent" {
    _posts ok
    _install
    _is_finished
    grep -qx 'post saved=600' "${CALLS}"
    [ "$(_count me)" -eq 0 ]
}

@test "1246: without a place for the credentials no setup request is sent" {
    _posts ok
    install() { return 1; }
    _install
    [ "$status" -ne 0 ]
    [ "$(_count post)" -eq 0 ]
    [[ "${output}" == *"${INFLUX_SETUP_FILE}"* ]]
}

@test "1246: credentials that could not be written whole are not sent" {
    _posts ok
    # As on a full disk: the file is made, and the writes to it fail.
    ln -s /dev/full "${INFLUX_SETUP_FILE}"
    install() { return 0; }
    _install
    [ "$status" -ne 0 ]
    [ "$(_count post)" -eq 0 ]
}

@test "1246: a refused setup is sent again by the next install, with the same credentials" {
    _posts refuse
    _install
    _is_kept
    [ "$(_count post)" -eq 10 ]
    _posts ok
    _install
    _is_finished
    [ "$(_sent_tokens)" -eq 1 ]
}

@test "1246: a setup carried out without a reply is finished in the same install" {
    _posts lost
    _install
    _is_finished
    [ "$(_count post)" -eq 1 ]
}

@test "1246: a setup that timed out and is still under way is waited for" {
    _posts late
    _install
    _is_finished
    [ "$(_count post)" -eq 1 ]
    [ "$(_count me)" -eq 4 ]
}

@test "1246: one that takes longer than that is finished by the next install" {
    REFUSALS=13
    _posts late
    _install
    _is_kept
    [ "$(_count influx)" -eq 0 ]
    _install
    _is_finished
    [ "$(_count post)" -eq 1 ]
}

@test "1246: a setup carried out after the install gave up is finished by the next one" {
    _posts hang
    _install
    _is_kept
    touch "${IDB}/user"
    tail -n 1 "${BODIES}" | jq -r .token >"${IDB}/token"
    : >"${CALLS}"
    _install
    _is_finished
    [ "$(_count post)" -eq 0 ]
}

@test "1246: a setup that stopped halfway is not taken for done, and its password is kept" {
    _posts half
    _install
    _is_kept
    [[ "${output}" != *"bootstrapped"* ]]
    : >"${CALLS}"
    _install
    _is_kept
    [ "$(_count post)" -eq 0 ]
    [[ "${output}" == *"does not accept the admin token"* ]]
}

@test "1246: saved credentials that do not work give way to the recorded ones" {
    _posts hang
    _install
    _is_kept
    # Someone else set it up meanwhile, and wrote the tokens down.
    touch "${IDB}/user"
    echo other >"${IDB}/token"
    printf 'INFLUXDB_WRITE_TOKEN=w\nINFLUXDB_READ_TOKEN=r\nGRAFANA_ADMIN_PASSWORD=p\n' >"${OBSERVABILITY_ENV_FILE}"
    cp "${OBSERVABILITY_ENV_FILE}" "${T}/before"
    _install
    [ "$status" -eq 0 ]
    cmp "${OBSERVABILITY_ENV_FILE}" "${T}/before"
    grep -qx 'INFLUXDB_TOKEN=w' "${RUNTIME_ENV_FILE}"
    # InfluxDB may have been set up halfway with them: only the operator knows.
    [ -s "${INFLUX_SETUP_FILE}" ]
    [[ "${output}" == *"does not accept the admin token in ${INFLUX_SETUP_FILE}"*"delete that file"* ]]
    [ "$(_waited)" -eq 55 ]
}

@test "1246: credentials that could not be checked are kept, and nothing else is done" {
    _posts hang
    _install
    touch "${IDB}/user"
    ME=hang
    _install
    _is_kept
    [[ "${output}" != *"does not accept"* ]]
    [ "$(_count influx)" -eq 0 ]
}

# A file that is not whole was never sent: new credentials take its place.
_damaged() {
    printf '%s\n' "$1" >"${INFLUX_SETUP_FILE}"
    chmod 644 "${INFLUX_SETUP_FILE}"
    _posts ok
    _install
    _is_finished
    grep -qx 'post saved=600' "${CALLS}"
}

@test "1246: an empty credentials file is not used" {
    _damaged ''
}

@test "1246: a credentials file with a short token is not used" {
    _damaged "$(printf 'INFLUXDB_ADMIN_PASSWORD=%s\nINFLUXDB_ADMIN_TOKEN=abc' "$(printf 'a%.0s' {1..64})")"
}

@test "1246: a credentials file without the token is not used" {
    _damaged "INFLUXDB_ADMIN_PASSWORD=$(printf 'a%.0s' {1..64})"
}

@test "1246: a damaged credentials file does not stand in the way of an InfluxDB that is set up" {
    _posts ok
    _install
    _is_finished
    : >"${INFLUX_SETUP_FILE}"
    : >"${CALLS}"
    _install
    _is_finished
    [ "$(_count me)" -eq 0 ]
    [ "$(_count post)" -eq 0 ]
}

@test "1246: when only the tokens are missing, the next install makes them and records it all" {
    _posts ok
    INFLUX_FAILS=1
    _install
    [ "$status" -ne 0 ]
    [ -s "${INFLUX_SETUP_FILE}" ]
    INFLUX_FAILS=0
    _install
    _is_finished
    [ "$(_count post)" -eq 1 ]
}

@test "1246: a file left by an install that did finish is removed, and nothing is made again" {
    _posts ok
    _install
    _is_finished
    grep -E '^INFLUXDB_ADMIN_(PASSWORD|TOKEN)=' "${OBSERVABILITY_ENV_FILE}" >"${INFLUX_SETUP_FILE}"
    cp "${OBSERVABILITY_ENV_FILE}" "${T}/before"
    : >"${CALLS}"
    _install
    _is_finished
    [ "$(_count influx)" -eq 0 ]
    cmp "${OBSERVABILITY_ENV_FILE}" "${T}/before"
}

@test "1246: the credentials file stays until they are recorded" {
    _posts ok
    ln -s /dev/full "${OBSERVABILITY_ENV_FILE}"
    install() { [[ "${!#}" == "${OBSERVABILITY_ENV_FILE}" ]] || command install -m 600 /dev/null "${!#}"; }
    _install
    [ "$status" -ne 0 ]
    [ -s "${INFLUX_SETUP_FILE}" ]
}

@test "1246: the setup ends, also when every request hangs" {
    _posts hang
    _install
    _is_kept
    [ "$(_waited)" -eq 124 ]
    # InfluxDB says that it is set up, but never answers for the token.
    ME=hang
    _posts half
    _install
    _is_kept
    [ "$(_waited)" -eq 175 ]
}
