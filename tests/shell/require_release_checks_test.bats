#!/usr/bin/env bats
# The release gate: a tag is published only when Extended Checks and Hardening
# both passed at the tagged commit. gh is a stub that records its arguments and
# answers `api .../workflows/<file>/runs` with the JSON in RUNS_<file stem>,
# shaped like GitHub's list-workflow-runs response; nothing reaches GitHub.

SCRIPT="${BATS_TEST_DIRNAME}/../../.github/scripts/require-release-checks.sh"
SHA_FULL="0d1c3c5bd36ee1d16786e45ee872e395b31d14b3"

# run_obj <id> <workflow file> <name> <event> <status> <conclusion|null>
run_obj() {
    local conclusion="$6"
    [[ "${conclusion}" != "null" ]] && conclusion="\"${conclusion}\""
    printf '{"id":%s,"name":"%s","path":".github/workflows/%s","event":"%s","status":"%s","conclusion":%s,"head_sha":"%s","head_branch":"main","run_attempt":1,"html_url":"https://github.com/anolishq/anolis/actions/runs/%s","created_at":"2026-12-27T19:31:12Z"}' \
        "$1" "$3" "$2" "$4" "$5" "${conclusion}" "${SHA_FULL}" "$1"
}

# runs_json [run object...]: newest first, as the API orders them.
runs_json() {
    local IFS=,
    printf '{"total_count":%s,"workflow_runs":[%s]}' "$#" "$*"
}

setup() {
    export GH_REPO="anolishq/anolis" SHA="${SHA_FULL}" GITHUB_REF_NAME="v9.9.9"
    export GH_LOG="${BATS_TEST_TMPDIR}/gh.log"
    RUNS_extended=$(runs_json "$(run_obj 101 extended.yml "Extended Checks" push completed success)")
    RUNS_hardening=$(runs_json "$(run_obj 201 hardening.yml Hardening push completed success)")
    export RUNS_extended RUNS_hardening
    mkdir -p "${BATS_TEST_TMPDIR}/bin"
    cat > "${BATS_TEST_TMPDIR}/bin/gh" <<'STUB'
#!/usr/bin/env bash
printf '%s\n' "$*" >> "${GH_LOG}"
[[ -n "${API_FAILS:-}" ]] && exit 1
case "$2" in
    */workflows/extended.yml/runs\?*) printf '%s' "${RUNS_extended}" ;;
    */workflows/hardening.yml/runs\?*) printf '%s' "${RUNS_hardening}" ;;
    *) exit 1 ;;
esac
STUB
    chmod +x "${BATS_TEST_TMPDIR}/bin/gh"
    export PATH="${BATS_TEST_TMPDIR}/bin:${PATH}"
}

@test "release gate: both passed at the commit lets the release go" {
    run bash "${SCRIPT}"
    [ "${status}" -eq 0 ]
    [[ "${output}" == *"Extended Checks: passed at ${SHA_FULL}"* ]]
    [[ "${output}" == *"Hardening: passed at ${SHA_FULL}"* ]]
    grep -q "^api repos/anolishq/anolis/actions/workflows/extended.yml/runs?head_sha=${SHA_FULL}&per_page=100$" "${GH_LOG}"
    grep -q "^api repos/anolishq/anolis/actions/workflows/hardening.yml/runs?head_sha=${SHA_FULL}&per_page=100$" "${GH_LOG}"
}

@test "release gate: a failed run stops the release and names the workflow" {
    RUNS_extended=$(runs_json "$(run_obj 102 extended.yml "Extended Checks" push completed failure)")
    run bash "${SCRIPT}"
    [ "${status}" -eq 1 ]
    [[ "${output}" == *"::error::Extended Checks: failed at ${SHA_FULL}, latest run failure https://github.com/anolishq/anolis/actions/runs/102"* ]]
    [[ "${output}" == *"Hardening: passed"* ]]
}

@test "release gate: a run still in progress stops the release with a re-run hint" {
    RUNS_hardening=$(runs_json "$(run_obj 202 hardening.yml Hardening push in_progress null)")
    run bash "${SCRIPT}"
    [ "${status}" -eq 1 ]
    [[ "${output}" == *"::error::Hardening: still running at ${SHA_FULL}"*"Re-run this release once it passes."* ]]
}

@test "release gate: a queued run counts as still running" {
    RUNS_hardening=$(runs_json "$(run_obj 203 hardening.yml Hardening schedule queued null)")
    run bash "${SCRIPT}"
    [ "${status}" -eq 1 ]
    [[ "${output}" == *"Hardening: still running"* ]]
}

@test "release gate: no run at the commit stops the release with the dispatch step" {
    RUNS_extended=$(runs_json)
    run bash "${SCRIPT}"
    [ "${status}" -eq 1 ]
    [[ "${output}" == *"::error::Extended Checks: no run at ${SHA_FULL}"*"gh workflow run extended.yml --ref v9.9.9"* ]]
}

@test "release gate: both missing reports both before failing" {
    RUNS_extended=$(runs_json) RUNS_hardening=$(runs_json)
    run bash "${SCRIPT}"
    [ "${status}" -eq 1 ]
    [[ "${output}" == *"Extended Checks: no run"* ]]
    [[ "${output}" == *"Hardening: no run"* ]]
}

@test "release gate: a dispatched pass after a failed push run satisfies it" {
    RUNS_extended=$(runs_json \
        "$(run_obj 104 extended.yml "Extended Checks" workflow_dispatch completed success)" \
        "$(run_obj 103 extended.yml "Extended Checks" push completed failure)")
    run bash "${SCRIPT}"
    [ "${status}" -eq 0 ]
    [[ "${output}" == *"Extended Checks: passed at ${SHA_FULL} (https://github.com/anolishq/anolis/actions/runs/104)"* ]]
}

@test "release gate: a cancelled run is not a pass" {
    RUNS_extended=$(runs_json "$(run_obj 105 extended.yml "Extended Checks" push completed cancelled)")
    run bash "${SCRIPT}"
    [ "${status}" -eq 1 ]
    [[ "${output}" == *"Extended Checks: failed"*"latest run cancelled"* ]]
}

@test "release gate: a failed query is not a pass" {
    export API_FAILS=1
    run bash "${SCRIPT}"
    [ "${status}" -eq 1 ]
    [[ "${output}" == *"Extended Checks: the runs at ${SHA_FULL} could not be listed"* ]]
    [[ "${output}" == *"Hardening: the runs at ${SHA_FULL} could not be listed"* ]]
}

@test "release gate: a missing commit id stops before calling gh" {
    unset SHA
    run bash "${SCRIPT}"
    [ "${status}" -ne 0 ]
    [[ "${output}" == *"SHA is required"* ]]
    [ ! -s "${GH_LOG}" ]
}
