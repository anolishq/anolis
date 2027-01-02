#!/usr/bin/env bats
# #96: a secret in a command's arguments is readable through `ps` by any local
# user while the command runs. curl, influx and sed are programs here, not
# functions, so what is recorded is what `ps` would show.

INSTALL_SH="${BATS_TEST_DIRNAME}/../../tools/install.sh"

setup() {
    export ANOLIS_INSTALL_SH_NO_MAIN=1
    T="${BATS_TEST_TMPDIR}"
    ETC="${T}/etc/anolis"
    CLI_CONFIG="${T}/root/.influxdbv2/configs"
    mkdir -p "${ETC}" "${T}/bin" "${T}/sums"
    # shellcheck disable=SC1090
    source <(sed -E \
        -e "s|^readonly ([A-Z_]+)=\"/etc/anolis/|readonly \\1=\"${ETC}/|" \
        -e "s|^readonly INFLUX_CLI_CONFIG=.*|readonly INFLUX_CLI_CONFIG=\"${CLI_CONFIG}\"|" \
        "${INSTALL_SH}")
    set +u
    [[ "${OBSERVABILITY_ENV_FILE}" == "${ETC}/observability.env" ]]
    [[ "${INFLUX_CLI_CONFIG}" == "${CLI_CONFIG}" ]]

    export ARGV="${T}/argv.log" STDIN="${T}/stdin.log" ONBOARDED="${T}/onboarded" REAL_SED
    REAL_SED="$(command -v sed)"
    : >"${ARGV}"
    : >"${STDIN}"

    # InfluxDB's setup endpoint, and GitHub's downloads.
    cat >"${T}/bin/curl" <<'STUB'
#!/usr/bin/env bash
printf 'curl %s\n' "$*" >>"${ARGV}"
[[ " $* " == *" @- "* ]] && in="$(cat)" && printf '%s\n' "${in}" >>"${STDIN}"
out=/dev/stdout
for ((i = 1; i <= $#; i++)); do [[ "${!i}" == -o ]] && { j=$((i + 1)); out="${!j}"; }; done
case "$*" in
    *github.com*SHA256SUMS*) (cd "${out%/*}" && sha256sum a.tar.gz) >"${out}" ;;
    *github.com*) echo asset >"${out}" ;;
    */api/v2/setup*)
        if [[ " $* " != *" @- "* ]]; then
            [[ -e "${ONBOARDED}" ]] && echo '{"allowed": false}' || echo '{"allowed": true}'
        elif [[ "${SETUP_FAIL:-0}" == 1 ]]; then
            printf '{"code":"invalid","message":"bad request: %s"}\n' "${in}"
            exit 22
        else
            touch "${ONBOARDED}"
            printf '{"auth": %s}\n' "${in}"
        fi ;;
esac
exit 0
STUB
    cat >"${T}/bin/influx" <<'STUB'
#!/usr/bin/env bash
printf 'influx %s\n' "$*" >>"${ARGV}"
printf 'influx INFLUX_TOKEN=%s\n' "${INFLUX_TOKEN:-}" >>"${STDIN}"
case "$1 $2" in
    "setup --force") touch "${ONBOARDED}" ;;
    "bucket list") printf 'b0cket1d\tanolis\t720h0m0s\n' ;;
    "auth create")
        [[ "$*" == *--write-bucket* ]] && t=fake-minted-write || t=fake-minted-read
        printf '{\n\t"token": "%s"\n}\n' "${t}" ;;
esac
STUB
    cat >"${T}/bin/sed" <<'STUB'
#!/usr/bin/env bash
printf 'sed %s\n' "$*" >>"${ARGV}"
exec "${REAL_SED}" "$@"
STUB
    printf '#!/bin/sh\n' >"${T}/bin/systemctl"
    chmod +x "${T}/bin/"*
    PATH="${T}/bin:${PATH}"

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
    sleep() { :; }
    _OBS_GRAFANA_PW=fake-grafana-pw
    printf 'ANOLIS_API_TOKEN=x\n' >"${RUNTIME_ENV_FILE}"
    printf 'ANOLIS_EXPORT_AUTH_TOKEN=\nANOLIS_EXPORT_INFLUX_TOKEN=\n' >"${TELEMETRY_ENV_FILE}"
}

_env() { command sed -n "s/^$1=//p" "${OBSERVABILITY_ENV_FILE}"; }

@test "96: a fresh InfluxDB is set up with no secret in any command's arguments" {
    run _obs_setup_influx
    [ "$status" -eq 0 ]

    local name secret
    for name in ADMIN_PASSWORD ADMIN_TOKEN WRITE_TOKEN READ_TOKEN; do
        secret="$(_env "INFLUXDB_${name}")"
        [ "${#secret}" -ge 8 ]
        if grep -F -- "${secret}" "${ARGV}"; then echo "${name} is in the arguments above"; return 1; fi
        [[ "${output}" != *"${secret}"* ]]
    done

    # The secrets still got where they were going.
    jq -e --arg pw "$(_env INFLUXDB_ADMIN_PASSWORD)" --arg token "$(_env INFLUXDB_ADMIN_TOKEN)" \
        'select(.password == $pw and .token == $token and .username == "admin" and .org == "anolis"
            and .bucket == "anolis" and .retentionPeriodSeconds == 2592000)' <(grep '^{' "${STDIN}")
    [ "$(grep -c "^influx INFLUX_TOKEN=$(_env INFLUXDB_ADMIN_TOKEN)$" "${STDIN}")" -eq 3 ]
    grep -qx 'ANOLIS_EXPORT_INFLUX_TOKEN=fake-minted-read' "${TELEMETRY_ENV_FILE}"
    grep -qx 'ANOLIS_EXPORT_AUTH_TOKEN=' "${TELEMETRY_ENV_FILE}"
    grep -qx 'INFLUXDB_TOKEN=fake-minted-write' "${RUNTIME_ENV_FILE}"
}

@test "96: setup leaves root the influx CLI config that a stripped host is recovered from" {
    _obs_setup_influx
    [ "$(stat -c %a "${CLI_CONFIG}")" = 600 ]
    python3 - "${CLI_CONFIG}" "$(_env INFLUXDB_ADMIN_TOKEN)" <<'PY'
import sys, tomllib

with open(sys.argv[1], "rb") as f:
    assert tomllib.load(f) == {
        "default": {"url": "http://127.0.0.1:8086", "token": sys.argv[2], "org": "anolis", "active": True}
    }
PY
}

@test "96: a refused setup reports InfluxDB's reason without the secrets, and leaves no config" {
    export SETUP_FAIL=1
    run _obs_setup_influx
    [ "$status" -ne 0 ]
    [[ "${output}" == *"bad request"* ]]
    local body
    body="$(grep '^{' "${STDIN}" | head -1)"
    [[ "${output}" != *"$(jq -r .password <<<"${body}")"* ]]
    [[ "${output}" != *"$(jq -r .token <<<"${body}")"* ]]
    [ ! -e "${CLI_CONFIG}" ]
    [ ! -e "${OBSERVABILITY_ENV_FILE}" ]
}

@test "96: a CLI config already there is kept, and stops the setup before InfluxDB changes" {
    mkdir -p "${CLI_CONFIG%/*}"
    echo '# mine' >"${CLI_CONFIG}"
    run _obs_setup_influx
    [ "$status" -ne 0 ]
    [[ "${output}" == *"${CLI_CONFIG}"* ]]
    [ "$(cat "${CLI_CONFIG}")" = '# mine' ]
    [ ! -e "${ONBOARDED}" ]
}

@test "96: retention is sent in seconds, and one that cannot be read stops the setup" {
    local pair
    for pair in 720h=2592000 30d=2592000 2w=1209600 1d12h=129600 90m=5400 08h=28800 0=0; do
        OBSERVABILITY_RETENTION="${pair%=*}"
        [ "$(_obs_retention_seconds)" = "${pair#*=}" ]
    done
    for OBSERVABILITY_RETENTION in 30 h 1.5h 720h, -1h 500ms "1h 1h"; do
        run _obs_retention_seconds
        [ "$status" -ne 0 ]
    done
    run _obs_setup_influx
    [ "$status" -ne 0 ]
    [[ "${output}" == *OBSERVABILITY_RETENTION* ]]
    [ ! -e "${ONBOARDED}" ]
}

@test "96: GITHUB_TOKEN goes to curl on stdin for every download" {
    GITHUB_TOKEN=fake-github-token
    run _stage_fetch acme/thing v1.0.0 a.tar.gz "${T}/sums"
    [ "$status" -eq 0 ]
    # The dashboards' own download; what it does with them is not looked at.
    PREFIX="${T}/prefix"
    mkdir -p "${PREFIX}/bin"
    printf '#!/bin/sh\necho anolis-runtime 1.0.0\n' >"${PREFIX}/bin/anolis-runtime"
    chmod +x "${PREFIX}/bin/anolis-runtime"
    run _obs_provision_grafana
    grep -q '^curl .*/anolis-1.0.0-observability.tar.gz$' "${ARGV}"
    [ "$(grep -c '^curl .*github.com' "${ARGV}")" -ge 4 ]
    if grep fake-github-token "${ARGV}"; then return 1; fi
    [ "$(grep -c '^Authorization: Bearer fake-github-token$' "${STDIN}")" -eq "$(grep -c '^curl .*github.com' "${ARGV}")" ]
}

@test "96: without GITHUB_TOKEN no authorization header is sent" {
    GITHUB_TOKEN=""
    run _stage_fetch acme/thing v1.0.0 a.tar.gz "${T}/sums"
    [ "$status" -eq 0 ]
    if grep -E 'Authorization|@-' "${ARGV}" "${STDIN}"; then return 1; fi
}
