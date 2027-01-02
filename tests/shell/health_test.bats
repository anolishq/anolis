#!/usr/bin/env bats
# Tests for the startup safe-state line in install.sh's health check (#471).
#
# Every install restarts the runtime, and the restart runs safety.on_startup
# again. phase_health already reads GET /v0/runtime/status; it now reports
# the startup_safe_state in that body, as a warning only when it was not
# achieved. _runtime_curl is a stub that prints a canned status body, so
# nothing here reaches a runtime or the host.

bats_require_minimum_version 1.5.0

INSTALL_SH="${BATS_TEST_DIRNAME}/../../tools/install.sh"

setup() {
    export ANOLIS_INSTALL_SH_NO_MAIN=1
    source "${INSTALL_SH}"
    set +u
    STATUS_URL="http://localhost:8080/v0/runtime/status"
    # Never the host's. Like one that gives no answer, unless a test says more.
    systemctl() { :; }
}

# The canned body for the next _runtime_curl call.
status_body() {
    STATUS_BODY="$1"
    _runtime_curl() { printf '%s' "${STATUS_BODY}"; }
}

# The report's lines with colour codes removed.
report() {
    _report_startup_safe_state "${STATUS_URL}" | sed 's/\x1b\[[0-9;]*m//g'
}

run_both_parsers() {
    # jq and python3 must agree; run the report once with each.
    run report
    jq_output="${output}"
    jq_status="${status}"
    jq() { return 127; }
    command() { [[ "$1" == -v && "$2" == jq ]] && return 1; builtin command "$@"; }
    run report
    unset -f jq command
    [ "${status}" -eq "${jq_status}" ] || return 1
    [ "${output}" == "${jq_output}" ] || { echo "python3: ${output}"; echo "jq: ${jq_output}"; return 1; }
}

@test "achieved: one ok line naming the rung" {
    status_body '{"version":"0.1.52","startup_safe_state":{"on_startup":"safe_state","ran":true,"software_safe_state":"hooks","safe_state_achieved":true,"failed_actions":[],"skipped_actions":[]}}'
    run_both_parsers
    [ "${status}" -eq 0 ]
    [ "${output}" == "✓ health: startup safe state achieved (hooks)" ]
}

@test "not achieved: a warning, then each failed and skipped call" {
    status_body '{"version":"0.1.52","startup_safe_state":{"on_startup":"safe_state","ran":true,"software_safe_state":"hooks","safe_state_achieved":false,"failed_actions":[{"device_handle":"bread0/dcmt0","function":"set_mode","success":false,"error":"SET command refused: WATCHDOG_TRIP"}],"skipped_actions":[{"device_handle":"bread0/rlht0","function":"set_mode","reason":"device absent at startup"}]}}'
    run_both_parsers
    [ "${status}" -eq 0 ]
    expected=$(printf '%s\n' \
        "⚠ health: startup safe state NOT achieved" \
        "    bread0/dcmt0 set_mode: SET command refused: WATCHDOG_TRIP" \
        "    bread0/rlht0 set_mode: skipped, device absent at startup")
    [ "${output}" == "${expected}" ]
}

@test "not run under on_startup: leave: a skip line, not a warning" {
    status_body '{"version":"0.1.52","startup_safe_state":{"on_startup":"leave","ran":false,"software_safe_state":"hooks","safe_state_achieved":false,"failed_actions":[]}}'
    run_both_parsers
    [ "${status}" -eq 0 ]
    [ "${output}" == "→ health: startup safe state not run (on_startup: leave)" ]
}

@test "not run with no software safe state declared: a skip line" {
    status_body '{"version":"0.1.52","startup_safe_state":{"on_startup":"safe_state","ran":false,"software_safe_state":"none","safe_state_achieved":false,"failed_actions":[]}}'
    run_both_parsers
    [ "${status}" -eq 0 ]
    [ "${output}" == "→ health: startup safe state not run (no software safe state declared)" ]
}

@test "a runtime that does not report it: no line" {
    status_body '{"version":"0.1.44","mode":"MANUAL"}'
    run_both_parsers
    [ "${status}" -eq 0 ]
    [ "${output}" == "" ]
}

@test "phase_health prints the line and still passes when it was not achieved" {
    status_body '{"version":"0.1.52","startup_safe_state":{"on_startup":"safe_state","ran":true,"software_safe_state":"zero","safe_state_achieved":false,"failed_actions":[{"device_handle":"bread0/dcmt0","function":"set_open_loop","success":false,"error":"refused"}]}}'
    _runtime_port() { echo 8080; }
    _run_registry_available() { return 0; }
    _check_provider_liveness() { :; }
    NO_START=0
    HEALTH_FAILED=0

    run phase_health
    [ "${status}" -eq 0 ]
    [[ "${output}" == *"health: startup safe state NOT achieved"* ]]
    [[ "${output}" == *"    bread0/dcmt0 set_open_loop: refused"* ]]
    phase_health >/dev/null
    [ "${HEALTH_FAILED}" -eq 0 ]
}

# #616: a safe state the config cannot express on these devices fails the
# same way on every restart and every e-stop, so the install fails. The
# runtime says so with cause "config" on the failed action.
health_with() {
    status_body "$1"
    _runtime_port() { echo 8080; }
    _run_registry_available() { return 0; }
    _check_provider_liveness() { :; }
    NO_START=0
    HEALTH_FAILED=0
    SAFE_STATE_UNPLANNABLE=0
}

UNPLANNABLE='{"version":"0.2.0","startup_safe_state":{"on_startup":"safe_state","ran":true,"software_safe_state":"zero","safe_state_achieved":false,"failed_actions":[{"device_handle":"sim0/relayio0","function":"set_relay_ch1","success":false,"error":"cannot zero required non-numeric argument '\''enabled'\''","cause":"config"},{"device_handle":"sim0/tempctl0","function":"set_relay","success":false,"error":"cannot zero required non-numeric argument '\''state'\''","cause":"config"}],"skipped_actions":[]}}'

@test "616: a safe state the config cannot plan fails the install, naming the first refused action" {
    health_with "${UNPLANNABLE}"
    run_both_parsers
    [[ "${output}" == *"safety.safe_state cannot run on this machine's devices"* ]]
    [[ "${output}" == *"sim0/relayio0 set_relay_ch1: cannot zero required non-numeric argument 'enabled'"* ]]
    phase_health >/dev/null
    [ "${SAFE_STATE_UNPLANNABLE}" -eq 1 ]
    run phase_summary
    summary=$(sed 's/\x1b\[[0-9;]*m//g' <<< "${output}")
    [[ "${summary}" == *"sim0/relayio0 set_relay_ch1"*"the install did NOT succeed"* ]]
    [[ "${summary}" == *"Fix safety.safe_state in"* ]]
}

@test "616: a safe state that ran and failed on a tripped board stays a warning" {
    health_with '{"version":"0.2.0","startup_safe_state":{"on_startup":"safe_state","ran":true,"software_safe_state":"hooks","safe_state_achieved":false,"failed_actions":[{"device_handle":"bread0/dcmt0","function":"set_mode","success":false,"error":"SET command refused: WATCHDOG_TRIP","cause":"run"}],"skipped_actions":[]}}'
    run_both_parsers
    [[ "${output}" == *"health: startup safe state NOT achieved"* ]]
    [[ "${output}" != *"cannot run on this machine"* ]]
    phase_health >/dev/null
    [ "${SAFE_STATE_UNPLANNABLE}" -eq 0 ]
    [ "${HEALTH_FAILED}" -eq 0 ]
}

@test "616: a runtime that does not report a cause keeps today's warning" {
    health_with '{"version":"0.1.57","startup_safe_state":{"on_startup":"safe_state","ran":true,"software_safe_state":"zero","safe_state_achieved":false,"failed_actions":[{"device_handle":"sim0/relayio0","function":"set_relay_ch1","success":false,"error":"cannot zero required non-numeric argument '\''enabled'\''"}],"skipped_actions":[]}}'
    run_both_parsers
    [[ "${output}" == *"health: startup safe state NOT achieved"* ]]
    phase_health >/dev/null
    [ "${SAFE_STATE_UNPLANNABLE}" -eq 0 ]
}

@test "616: the install exits non-zero for a safe state that cannot be planned, and only then" {
    health_with "${UNPLANNABLE}"
    phase_health >/dev/null
    _install_failed
    health_with '{"version":"0.2.0","startup_safe_state":{"on_startup":"safe_state","ran":true,"software_safe_state":"hooks","safe_state_achieved":false,"failed_actions":[{"device_handle":"bread0/dcmt0","function":"set_mode","success":false,"error":"SET command refused: WATCHDOG_TRIP","cause":"run"}],"skipped_actions":[]}}'
    phase_health >/dev/null
    ! _install_failed
    grep -q '^    if _install_failed; then$' "${INSTALL_SH}"  # main() decides the exit with it
}

# #640: the stop plans each output on its own. A plan that mixes setpoints and
# zeroes is reported by name, and an output it cannot drive is a cause
# "config" action, which fails the install as #634 promised.
@test "640: a mixed plan that was achieved: one ok line naming it" {
    status_body '{"version":"0.11.0","startup_safe_state":{"on_startup":"safe_state","ran":true,"software_safe_state":"mixed","safe_state_achieved":true,"failed_actions":[],"skipped_actions":[]}}'
    run_both_parsers
    [ "${status}" -eq 0 ]
    [ "${output}" == "✓ health: startup safe state achieved (mixed)" ]
}

@test "640: an output no setpoint or zero can drive fails the install, naming it and why" {
    health_with '{"version":"0.11.0","startup_safe_state":{"on_startup":"safe_state","ran":true,"software_safe_state":"setpoints","safe_state_achieved":false,"failed_actions":[{"device_handle":"sim0/motorctl0","function":"set_motor_duty","success":false,"error":"setpoint: Argument '\''duty'\'': Value -5 below minimum 0","cause":"config"}],"skipped_actions":[]}}'
    run_both_parsers
    [[ "${output}" == *"safety.safe_state cannot run on this machine's devices: sim0/motorctl0 set_motor_duty: setpoint: Argument 'duty': Value -5 below minimum 0"* ]]
    phase_health >/dev/null
    [ "${SAFE_STATE_UNPLANNABLE}" -eq 1 ]
    _install_failed
}

# The summary of an install that is going to exit 1 must not say it is
# complete, and the failure stays the last thing it shows (#616).
summary_text() { sed 's/\x1b\[[0-9;]*m//g' <<< "$1" | sed '/^[[:space:]]*$/d'; }

@test "616: a safe state that cannot be planned: no 'installation complete', and the failure is last" {
    health_with "${UNPLANNABLE}"
    phase_health >/dev/null
    run phase_summary
    summary=$(summary_text "${output}")
    [[ "${summary}" != *"Anolis installation complete"* ]]
    [[ "${summary}" == *"Anolis installed, but NOT ready"* ]]
    [[ "$(tail -2 <<< "${summary}")" == *"the install did NOT succeed"*"Fix safety.safe_state in"* ]]
}

@test "616: a runtime that did not come up: no 'installation complete', and the failure is last" {
    health_with '{}'
    HEALTH_FAILED=1
    run phase_summary
    summary=$(summary_text "${output}")
    [[ "${summary}" != *"Anolis installation complete"* ]]
    [[ "${summary}" == *"Anolis installed, but NOT ready"* ]]
    [[ "$(tail -1 <<< "${summary}")" == *"Runtime did not come up — the install did NOT succeed."* ]]
}

@test "616: an install that succeeded still says it is complete" {
    health_with '{}'
    run phase_summary
    summary=$(summary_text "${output}")
    [[ "${summary}" == *"Anolis installation complete"* ]]
    [[ "${summary}" != *"NOT ready"* ]]
    [[ "${summary}" != *"did NOT succeed"* ]]
}

# #536: the offline --local route needs no curl on the target, but every
# health check is a curl call. PATH here is a directory of links to every
# command on the test's own PATH except curl, so `command -v curl` finds
# nothing, as on such a target. sleep is a stub that counts the polls, so a
# health check that waits out its timeout shows up as polls, not as minutes.
path_without_curl() {
    local bin="${BATS_TEST_TMPDIR}/bin" dir i
    local -a dirs
    mkdir -p "${bin}"
    IFS=: read -ra dirs <<< "${PATH}"
    # Last directory first, with -f: the first PATH entry for a name wins.
    for ((i = ${#dirs[@]} - 1; i >= 0; i--)); do
        dir="${dirs[i]}"
        [[ -d "${dir}" ]] || continue
        compgen -G "${dir}/*" >/dev/null || continue
        ln -sf "${dir}"/* "${bin}/"
    done
    rm -f "${bin}/curl"
    printf '%s' "${bin}"
}

health_without_curl() {
    PREFIX="${BATS_TEST_TMPDIR}/prefix"
    _runtime_port() { echo 8080; }
    _runtime_api_token() { :; }
    NO_START=0
    HEALTH_FAILED=0
    HEALTH_NOT_CHECKED=0
    RUNTIME_RESTART_FAILED=0
    SAFE_STATE_UNPLANNABLE=0
    POLLS="${BATS_TEST_TMPDIR}/polls"
    : > "${POLLS}"
    sleep() { echo poll >> "${POLLS}"; }
    NO_CURL_PATH=$(path_without_curl)
}

@test "536: no curl on the target: the health check is skipped at once, naming what it did not check" {
    health_without_curl
    PATH="${NO_CURL_PATH}" run phase_health
    PATH="${NO_CURL_PATH}" command -v curl && return 1  # the PATH really has no curl
    [ "${status}" -eq 0 ]
    plain=$(sed 's/\x1b\[[0-9;]*m//g' <<< "${output}")
    [[ "${plain}" == *"⚠ health: not checked: curl not found"* ]]
    [[ "${plain}" == *"runtime status, run registry, startup safe state and provider liveness"* ]]
    [[ "${plain}" != *"not responding"* ]]
    [[ "${plain}" != *"systemctl"* && "${plain}" != *"journalctl"* ]]
    [ ! -s "${POLLS}" ]
}

@test "536: no curl on the target: the install does not fail on it" {
    health_without_curl
    PATH="${NO_CURL_PATH}" phase_health >/dev/null
    [ "${HEALTH_FAILED}" -eq 0 ]
    ! _install_failed
    # The summary's headline says the checks were skipped, not that all is well.
    run phase_summary
    summary=$(summary_text "${output}")
    [[ "${summary}" == *"Anolis installed — health NOT checked (curl not found)"* ]]
    [[ "${summary}" != *"Anolis installation complete"* ]]
    [[ "${summary}" != *"did NOT succeed"* ]]
}

@test "536: no curl, and the restart itself failed: the install still fails, saying why" {
    health_without_curl
    mkdir -p "${PREFIX}/.prev" && : > "${PREFIX}/.prev/anolis-runtime"  # an upgrade
    systemctl() { return 1; }
    phase_start >/dev/null
    systemctl() { :; }
    PATH="${NO_CURL_PATH}" phase_health >/dev/null
    [ "${HEALTH_FAILED}" -eq 1 ]
    _install_failed
    [ ! -s "${POLLS}" ]
    run phase_summary
    summary=$(summary_text "${output}")
    [[ "${summary}" == *"Anolis installed, but NOT ready"* ]]
    [[ "${summary}" == *"systemctl restart anolis-runtime failed — the install did NOT succeed."* ]]
    [[ "$(tail -1 <<< "${summary}")" == *"--rollback"* ]]
    [[ "${summary}" != *"Runtime did not come up"* ]]
}

# #744: with curl present, a failed restart was read only through the poll, so
# anything answering on the port (the old runtime the failed restart left
# running) passed the install. The restart now fails it on every path.
@test "744: the restart failed but something answers on the port: the install still fails, saying why" {
    health_with '{"version":"0.0.0"}'
    PREFIX="${BATS_TEST_TMPDIR}/prefix"
    _runtime_api_token() { :; }
    HEALTH_NOT_CHECKED=0
    RUNTIME_RESTART_FAILED=0
    mkdir -p "${PREFIX}/.prev" && : > "${PREFIX}/.prev/anolis-runtime"
    systemctl() { return 1; }
    phase_start >/dev/null
    systemctl() { :; }
    [ "${RUNTIME_RESTART_FAILED}" -eq 1 ]
    phase_health >/dev/null
    _install_failed
    run phase_summary
    summary=$(summary_text "${output}")
    [[ "${summary}" == *"Anolis installed, but NOT ready"* ]]
    [[ "${summary}" != *"Anolis installation complete"* ]]
    [[ "${summary}" == *"systemctl restart anolis-runtime failed — the install did NOT succeed."* ]]
    [[ "${summary}" == *"journalctl -u anolis-runtime"* ]]
    [[ "${summary}" == *"--rollback"* ]]
}

# Review of #905: --rollback was offered on a first install too, where it
# dies "nothing to roll back".
@test "905: a failed restart on a first install does not offer --rollback" {
    health_with '{"version":"0.0.0"}'
    PREFIX="${BATS_TEST_TMPDIR}/first-install"
    _runtime_api_token() { :; }
    HEALTH_NOT_CHECKED=0
    RUNTIME_RESTART_FAILED=1
    systemctl() { return 1; }
    phase_health >/dev/null
    _install_failed
    run phase_summary
    summary=$(summary_text "${output}")
    [[ "${summary}" != *"--rollback"* ]]
    [[ "${summary}" == *"no previous install to roll back to"* ]]
}

# Review of #859: with the restart failed, the runtime that answers is the
# one from before the install, so the health check must not call it fine.
@test "744: the health check does not call the old runtime this install's" {
    health_with '{"version":"0.0.0"}'
    RUNTIME_RESTART_FAILED=1
    PRE_RESTART_PID=4242
    systemctl() { [[ "$*" == *"MainPID"* ]] && echo 4242; }
    _run_registry_available() { echo "REGISTRY CHECKED"; return 0; }
    run phase_health
    [[ "${output}" != *"health: runtime responding"* ]]
    [[ "${output}" == *"the restart failed: it is the one from before this install"* ]]
    [[ "${output}" != *"REGISTRY CHECKED"* ]]
}

# Review of #905: "the one from before this install" was asserted, not
# checked. With Restart=on-failure systemd can start the new binary after the
# failed restart; a different main pid is then not called the old one.
# Review of #917: with no runtime running before the restart (main pid 0),
# the health line said the answering one was "not the process that was
# running before", as if there had been one.
@test "917: with nothing running before the restart, the health line says so" {
    health_with '{"version":"0.0.0"}'
    RUNTIME_RESTART_FAILED=1
    PRE_RESTART_PID=0
    systemctl() { [[ "$*" == *"MainPID"* ]] && echo 5151; }
    _run_registry_available() { echo "REGISTRY CHECKED"; return 0; }
    run phase_health
    [[ "${output}" == *"none was running before it"* ]]
    [[ "${output}" != *"REGISTRY CHECKED"* ]]
}

@test "905: a runtime with a new main pid is not called the old one" {
    health_with '{"version":"0.0.0"}'
    RUNTIME_RESTART_FAILED=1
    PRE_RESTART_PID=4242
    systemctl() { [[ "$*" == *"MainPID"* ]] && echo 5151; }
    _run_registry_available() { echo "REGISTRY CHECKED"; return 0; }
    run phase_health
    [[ "${output}" != *"from before this install"* ]]
    [[ "${output}" != *"health: runtime responding"* ]]
    [[ "${output}" != *"REGISTRY CHECKED"* ]]
}

@test "536: control: the same PATH with a curl on it runs the health check" {
    health_without_curl
    cat > "${NO_CURL_PATH}/curl" <<'SH'
#!/usr/bin/env bash
printf '%s' '{"version":"0.1.99","status":"ok"}'
SH
    chmod +x "${NO_CURL_PATH}/curl"
    _run_registry_available() { return 0; }
    _check_provider_liveness() { :; }
    PATH="${NO_CURL_PATH}" run phase_health
    [ "${status}" -eq 0 ]
    [[ "${output}" == *"health: runtime responding (v0.1.99)"* ]]
    [[ "${output}" != *"not checked"* ]]
}

# #1244: the request for the startup safe state was made once, and nothing was
# said when it failed, so an install that had to fail passed. Here each request
# for /v0/runtime/status takes the next line of ANSWERS, and the last line
# repeats: a body, "fail" for a request that fails, or "500:<body>" for an HTTP
# error, which is a failure to curl only with -f.
ACHIEVED='{"version":"0.21.0","startup_safe_state":{"on_startup":"safe_state","ran":true,"software_safe_state":"hooks","safe_state_achieved":true,"failed_actions":[],"skipped_actions":[]}}'

answers() {
    ANSWERS="${BATS_TEST_TMPDIR}/answers"
    ASKED="${BATS_TEST_TMPDIR}/asked"
    SLEPT="${BATS_TEST_TMPDIR}/slept"
    printf '%s\n' "$@" >"${ANSWERS}"
    : >"${ASKED}"
    : >"${SLEPT}"
    sleep() { echo "$1" >>"${SLEPT}"; }
    _runtime_curl() {
        echo "${!#}" >>"${ASKED}"
        local answer
        answer=$(head -n 1 "${ANSWERS}")
        [[ $(wc -l <"${ANSWERS}") -le 1 ]] || { tail -n +2 "${ANSWERS}" >"${ANSWERS}.new" && mv "${ANSWERS}.new" "${ANSWERS}"; }
        [[ "${answer}" != fail ]] || return 28
        if [[ "${answer}" == 500:* ]]; then
            [[ "$1" != -*f* ]] || return 22
            answer="${answer#500:}"
        fi
        printf '%s' "${answer}"
    }
}

@test "1244: a request for the startup safe state that fails first gives the same report in the end" {
    local first
    for first in fail '500:{"error":"x"}' '' '<html>' '{"version":' 'null' '[]'; do
        echo "first answer: '${first}'"
        answers "${first}" "${ACHIEVED}"
        run report
        [ "${output}" == "✓ health: startup safe state achieved (hooks)" ]
        [ "$(wc -l <"${ASKED}")" -eq 2 ]
    done
    answers fail fail fail fail "${ACHIEVED}"
    run report
    [ "${output}" == "✓ health: startup safe state achieved (hooks)" ]
}

@test "1244: an answer that can be read is asked for once" {
    answers "${ACHIEVED}"
    run report
    [ "$(wc -l <"${ASKED}")" -eq 1 ]
    answers '{"version":"0.1.44","mode":"MANUAL"}'
    run report
    [ -z "${output}" ]
    [ "$(wc -l <"${ASKED}")" -eq 1 ]
}

@test "1244: a safe state that cannot run fails the install, also when the first requests fail" {
    health_with '{}'
    # The health check asks twice before, for the answer and for the version.
    answers '{"version":"0.21.0"}' '{"version":"0.21.0"}' fail '<html>' fail "${UNPLANNABLE}"
    phase_health >"${BATS_TEST_TMPDIR}/out"
    cat "${BATS_TEST_TMPDIR}/out"
    [ "${SAFE_STATE_UNPLANNABLE}" -eq 1 ]
    _install_failed
    ! grep -q 'not checked' "${BATS_TEST_TMPDIR}/out" || return 1
}

@test "1244: without an answer the install warns, names the way to read it, and does not fail" {
    health_with '{}'
    answers '{"version":"0.21.0"}' '{"version":"0.21.0"}' fail
    phase_health >"${BATS_TEST_TMPDIR}/out"
    plain=$(sed 's/\x1b\[[0-9;]*m//g' "${BATS_TEST_TMPDIR}/out")
    echo "${plain}"
    [[ "${plain}" == *"⚠ health: startup safe state not checked (GET /v0/runtime/status did not answer)"* ]]
    [[ "${plain}" == *"startup_safe_state"*"sudo sed -n 's/^ANOLIS_API_TOKEN=/Authorization: Bearer /p' ${RUNTIME_ENV_FILE} | curl -sS -H @- http://"*"/v0/runtime/status"* ]]
    [ "$(wc -l <"${ASKED}")" -eq 7 ]
    [ "$(awk '{ s += $1 } END { print s }' "${SLEPT}")" -eq 8 ]
    [ "${SAFE_STATE_UNPLANNABLE}" -eq 0 ]
    ! _install_failed
}

@test "1244: an answer that cannot be read is not called no answer" {
    answers '<html>'
    run_both_parsers
    [ "${status}" -eq 0 ]
    [[ "${output}" == *"⚠ health: startup safe state not checked (GET /v0/runtime/status answered, but the body was unreadable)"* ]]
    [[ "${output}" != *"did not answer"* ]]
}

@test "1244: an HTTP error is not called no answer, nor is its body read as a status" {
    answers '500:{"error":"x"}'
    run_both_parsers
    [ "${status}" -eq 0 ]
    [[ "${output}" == *"⚠ health: startup safe state not checked (GET /v0/runtime/status answered with an error)"* ]]
    [[ "${output}" != *"did not answer"* ]]
}

@test "1244: with the token in runtime.yaml the warning names that file, and prints no token" {
    PREFIX="${BATS_TEST_TMPDIR}/prefix"
    mkdir -p "${PREFIX}/config"
    printf 'http:\n  port: 8080\n  auth_enabled: true\n  auth_token: "fake-yaml-token"\n' >"${PREFIX}/config/runtime.yaml"
    answers fail
    run report
    [[ "${output}" == *"not checked"*"${STATUS_URL}"*"http.auth_token in ${PREFIX}/config/runtime.yaml"* ]]
    [[ "${output}" != *"fake-yaml-token"* && "${output}" != *"ANOLIS_API_TOKEN"* ]]
}

@test "1244: each request for the startup safe state has the limit that the 33 s count on" {
    PREFIX="${BATS_TEST_TMPDIR}/prefix"
    ARGS="${BATS_TEST_TMPDIR}/args"
    curl() { echo "$*" >>"${ARGS}"; return 28; }
    sleep() { :; }
    run report
    [ "$(wc -l <"${ARGS}")" -eq 5 ]
    [ "$(grep -c -- '--max-time 5 ' "${ARGS}")" -eq 5 ]
}

@test "1244: without a JSON parser the install warns, does not ask, and does not fail" {
    health_with '{}'
    answers '{"version":"0.21.0"}' '{"version":"0.21.0"}' "${UNPLANNABLE}"
    command() { [[ "$1" == -v && ( "$2" == jq || "$2" == python3 ) ]] && return 1; builtin command "$@"; }
    phase_health >"${BATS_TEST_TMPDIR}/out"
    unset -f command
    plain=$(sed 's/\x1b\[[0-9;]*m//g' "${BATS_TEST_TMPDIR}/out")
    [[ "${plain}" == *"⚠ health: startup safe state not checked (no JSON parser: install jq or python3)"* ]]
    [[ "${plain}" == *"startup_safe_state"*"/v0/runtime/status"* ]]
    [ "$(wc -l <"${ASKED}")" -eq 2 ]
    ! _install_failed
}

@test "1244: a run registry that did not answer is not reported as one that does not record" {
    health_with '{"version":"0.21.0"}'
    _run_registry_available() { return 2; }
    run phase_health
    [ "${status}" -eq 0 ]
    [[ "${output}" == *"⚠ health: run registry not checked (GET /v0/runs did not answer)"* ]]
    [[ "${output}" != *"NOT available"* && "${output}" != *"not being recorded"* ]]
    _run_registry_available() { return 1; }
    run phase_health
    [[ "${output}" == *"run registry NOT available"*"runs are not being recorded"* ]]
    [[ "${output}" != *"run registry not checked"* ]]
    _run_registry_available() { return 2; }
    phase_health >/dev/null
    ! _install_failed
}

# #1250: with http.enabled: false nothing can answer, and every install on such
# a machine waited out the 30 s and failed.
@test "1250: with the API off the health check is skipped at once, and the install does not fail" {
    health_with '{"version":"0.21.0"}'
    PREFIX="${BATS_TEST_TMPDIR}/prefix"
    mkdir -p "${PREFIX}/config"
    _runtime_curl() { echo asked >>"${BATS_TEST_TMPDIR}/asked"; return 7; }
    sleep() { echo waited >>"${BATS_TEST_TMPDIR}/asked"; }
    local off
    for off in false False no off; do
        printf 'http:\n  enabled: %s\n' "${off}" >"${PREFIX}/config/runtime.yaml"
        phase_health >"${BATS_TEST_TMPDIR}/out"
        plain=$(sed 's/\x1b\[[0-9;]*m//g' "${BATS_TEST_TMPDIR}/out")
        [[ "${plain}" == *"⚠ health: not checked: the API is off"* ]]
        [[ "${plain}" == *"runtime status, run registry, startup safe state and provider liveness"* ]]
        [[ "${plain}" == *"http.enabled"*"systemctl status anolis-runtime"* ]]
        [[ "${plain}" != *"Install curl"* ]]
        [ ! -e "${BATS_TEST_TMPDIR}/asked" ]
        if _install_failed; then return 1; fi
    done
    run phase_summary
    summary=$(summary_text "${output}")
    [[ "${summary}" == *"Anolis installed — health NOT checked (the API is off)"* ]]
    [[ "${summary}" != *"Anolis installation complete"* && "${summary}" != *"did NOT succeed"* ]]
    # A failed restart still fails it.
    RUNTIME_RESTART_FAILED=1
    phase_health >/dev/null
    _install_failed
}

@test "1250: control: with the API on, or not mentioned, the health check asks" {
    health_with '{"version":"0.21.0"}'
    PREFIX="${BATS_TEST_TMPDIR}/prefix"
    mkdir -p "${PREFIX}/config"
    local config
    for config in $'http:\n  enabled: true' $'http:\n  port: 8080' $'automation:\n  enabled: false' $'# http:\n#   enabled: false'; do
        printf '%s\n' "${config}" >"${PREFIX}/config/runtime.yaml"
        run phase_health
        [[ "${output}" == *"health: runtime responding (v0.21.0)"* ]]
    done
}

# #1254: without curl, or with the API off, a runtime that crashed after the
# restart passed. systemctl is a stub for a unit with Restart=on-failure and
# RestartSec=5, on a clock that only sleep moves. The runtime ends DIES_AT
# seconds after each start, or never when that is empty. With STAYS_DOWN it is
# not started again, as after an exit with status 0.
_unit() {
    DIES_AT="$1" STAYS_DOWN="${2:-}"
    CLOCK="${BATS_TEST_TMPDIR}/clock"
    STARTED="${BATS_TEST_TMPDIR}/started"
    echo 0 >"${CLOCK}"
    sleep() { echo $(($(cat "${CLOCK}") + $1)) >"${CLOCK}"; }
    systemctl() {
        case "$*" in
            "restart anolis-runtime") cat "${CLOCK}" >"${STARTED}" ;;
            "show -p MainPID --value anolis-runtime")
                # Before the install restarts it: the unit as it was.
                [[ -e "${STARTED}" ]] || { echo "${PID_BEFORE:-100}"; return; }
                local up=$(($(cat "${CLOCK}") - $(cat "${STARTED}")))
                if [[ -z "${DIES_AT}" ]]; then
                    echo 200
                elif [[ -n "${STAYS_DOWN}" ]]; then
                    if [[ ${up} -lt ${DIES_AT} ]]; then echo 200; else echo 0; fi
                elif [[ $((up % (DIES_AT + 5))) -lt ${DIES_AT} ]]; then
                    echo $((200 + up / (DIES_AT + 5)))
                else
                    echo 0
                fi
                ;;
            *) echo "unexpected: systemctl $*" >&2; return 1 ;;
        esac
    }
}

# An install from the restart on, for a runtime that HTTP cannot ask: $1 is
# no-curl or api-off. Sets plain and, as main() decides it, failed.
_install_without_http() {
    health_with ''
    PREFIX="${BATS_TEST_TMPDIR}/prefix"
    mkdir -p "${PREFIX}/config"
    _runtime_curl() { echo "asked over HTTP"; return 7; }
    HEALTH_NOT_CHECKED_WHY=""
    if [[ "$1" == api-off ]]; then
        printf 'http:\n  enabled: false\n' >"${PREFIX}/config/runtime.yaml"
    else
        : >"${PREFIX}/config/runtime.yaml"
        command() { [[ "$1 $2" != "-v curl" ]] || return 1; builtin command "$@"; }
    fi
    { phase_start; phase_health; phase_summary; } >"${BATS_TEST_TMPDIR}/out"
    failed=0
    _install_failed && failed=1
    unset -f command
    plain=$(sed 's/\x1b\[[0-9;]*m//g' "${BATS_TEST_TMPDIR}/out")
    echo "$1: ${plain}"
    [[ "${plain}" != *"asked over HTTP"* ]]
}

@test "1254: a runtime that crashes after the restart fails the install, also when HTTP cannot be asked" {
    local how at
    for how in no-curl api-off; do
        # After 2, systemd has started it again by the second look.
        for at in 0 1 2 4 7 14; do
            echo "${how}, dies ${at} s after each start"
            rm -f "${BATS_TEST_TMPDIR}/started"
            _unit "${at}"
            _install_without_http "${how}"
            [ "${failed}" -eq 1 ]
            [[ "${plain}" == *"health: the runtime stopped within 15 s of its restart"* ]]
            [[ "${plain}" == *"journalctl -u anolis-runtime"* ]]
            [[ "${plain}" == *"Anolis installed, but NOT ready"* ]]
            [[ "$(tail -n 1 <<< "$(summary_text "${plain}")")" == *"Runtime did not come up — the install did NOT succeed."* ]]
            [ "$(cat "${CLOCK}")" -le 15 ]
        done
    done
}

@test "1254: so does one that ends and is not started again" {
    _unit 2 stays-down
    _install_without_http api-off
    [ "${failed}" -eq 1 ]
}

@test "1254: a runtime that keeps running passes after 15 s, and the install says what it saw" {
    local how
    for how in no-curl api-off; do
        rm -f "${BATS_TEST_TMPDIR}/started"
        _unit ''
        _install_without_http "${how}"
        [ "${failed}" -eq 0 ]
        [[ "${plain}" == *"health: the runtime still runs 15 s after its restart"* ]]
        [[ "${plain}" == *"Anolis installed — health NOT checked"* ]]
        [ "$(cat "${CLOCK}")" -eq 15 ]
    done
    # One that ends after that is not seen: the docs say so.
    rm -f "${BATS_TEST_TMPDIR}/started"
    _unit 16
    _install_without_http api-off
    [ "${failed}" -eq 0 ]
}

@test "1254: control: when HTTP answers, systemd is neither asked nor waited for" {
    health_with '{"version":"0.21.0"}'
    PREFIX="${BATS_TEST_TMPDIR}/prefix"
    local does
    for does in systemctl sleep; do
        eval "${does}() { echo \"${does} \$*\" >>\"${BATS_TEST_TMPDIR}/asked\"; }"
    done
    run phase_health
    [[ "${output}" == *"health: runtime responding (v0.21.0)"* ]]
    [ ! -e "${BATS_TEST_TMPDIR}/asked" ]
}

@test "1254: what the unit did before the install does not count" {
    local before
    # It was stopped, or between two crashes, or ran as another process.
    for before in 0 4242; do
        rm -f "${BATS_TEST_TMPDIR}/started"
        PID_BEFORE="${before}"
        _unit ''
        _install_without_http api-off
        [ "${failed}" -eq 0 ]
    done
}

@test "1254: with --no-start the unit is neither asked nor waited for" {
    _unit 0
    health_with ''
    NO_START=1
    systemctl() { echo "systemctl $*" >>"${BATS_TEST_TMPDIR}/asked"; }
    phase_start >/dev/null
    phase_health >/dev/null
    if _install_failed; then return 1; fi
    [ ! -e "${BATS_TEST_TMPDIR}/asked" ]
    [ "$(cat "${CLOCK}")" -eq 0 ]
}

@test "1254: a systemctl that does not answer is no crash, and is not waited for" {
    _unit ''
    systemctl() { [[ "$1" != show ]]; }
    _install_without_http api-off
    [ "${failed}" -eq 0 ]
    [[ "${plain}" != *"still runs"* && "${plain}" != *"stopped within"* ]]
    [ "$(cat "${CLOCK}")" -eq 0 ]
    # Nor when it stops answering while it is watched.
    _unit ''
    systemctl() { case "$1" in show) if [[ "$(cat "${CLOCK}")" -eq 0 ]]; then echo 200; fi ;; esac; }
    _install_without_http api-off
    [ "${failed}" -eq 0 ]
    [[ "${plain}" != *"still runs"* && "${plain}" != *"stopped within"* ]]
}

@test "1254: after a restart that failed the unit is not watched" {
    _unit ''
    systemctl() { [[ "$1" == show ]] && echo 100; }
    _install_without_http api-off
    [ "${failed}" -eq 1 ]
    [[ "${plain}" != *"still runs"* ]]
    [ "$(cat "${CLOCK}")" -eq 0 ]
}
