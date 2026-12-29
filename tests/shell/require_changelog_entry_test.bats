#!/usr/bin/env bats
# The changelog check (#931), run in a throwaway repository on a merge commit
# like the one GitHub makes for a pull request. gh is a stub that answers with
# LABELS and records its arguments; nothing reaches GitHub.

SCRIPT="${BATS_TEST_DIRNAME}/../../.github/scripts/require-changelog-entry.sh"

setup() {
    export PR_AUTHOR="someone" PR_NUMBER=12 GH_REPO="anolishq/anolis" LABELS=""
    export GH_LOG="${BATS_TEST_TMPDIR}/gh.log"
    mkdir -p "${BATS_TEST_TMPDIR}/bin"
    cat > "${BATS_TEST_TMPDIR}/bin/gh" <<'STUB'
#!/usr/bin/env bash
printf '%s\n' "$*" >> "${GH_LOG}"
[[ -n "${GH_FAILS:-}" ]] && exit 1
printf '%b' "${LABELS}"
STUB
    chmod +x "${BATS_TEST_TMPDIR}/bin/gh"
    export PATH="${BATS_TEST_TMPDIR}/bin:${PATH}"

    git init -q -b main "${BATS_TEST_TMPDIR}/repo"
    cd "${BATS_TEST_TMPDIR}/repo"
    git config user.name t
    git config user.email t@example.invalid
    git config commit.gpgsign false
    mkdir -p core
    echo "a file long enough for git to see it as renamed" > core/old.cpp
    commit CHANGELOG.md
    git switch -q -c change
}

# commit <path>...: change each file and commit.
commit() {
    local path
    for path in "$@"; do
        mkdir -p "$(dirname "${path}")"
        echo "a line for ${path}" >> "${path}"
    done
    git add .
    git commit -q -m change
}

# check: merge the branch into a main that has moved on, then run the script.
# main's own commit adds a changelog entry, so taking it for part of the pull
# request would let the pull request pass.
check() {
    git switch -q main
    echo "an entry from main" > entry
    cat CHANGELOG.md >> entry
    mv entry CHANGELOG.md
    commit schemas/other.json
    git merge -q --no-ff -m merge change
    run bash "${SCRIPT}"
}

@test "931: a change under core/ with no entry fails and names the label" {
    commit core/a.cpp
    check
    [ "${status}" -eq 1 ]
    [[ "${output}" == *"  core/a.cpp"* ]]
    [[ "${output}" != *"schemas/other.json"* ]]
    [[ "${output}" == *"::error::"*"add the no-changelog label"* ]]
}

@test "931: a change under tools/ with no entry fails" {
    commit tools/install.sh
    check
    [ "${status}" -eq 1 ]
    [[ "${output}" == *"  tools/install.sh"* ]]
}

@test "931: a change under schemas/ with no entry fails" {
    commit schemas/a.json
    check
    [ "${status}" -eq 1 ]
    [[ "${output}" == *"  schemas/a.json"* ]]
}

@test "931: a change with CHANGELOG.md passes" {
    git switch -q main
    seq 20 > CHANGELOG.md
    commit CHANGELOG.md
    git switch -q -C change
    commit core/a.cpp CHANGELOG.md
    check
    [ "${status}" -eq 0 ]
    [ "${output}" = "CHANGELOG.md is changed" ]
}

@test "931: another file named CHANGELOG.md is not the changelog" {
    commit core/a.cpp docs/CHANGELOG.md
    check
    [ "${status}" -eq 1 ]
}

@test "931: a change outside the three folders passes" {
    commit docs/core/a.md tests/tools/a.py core.txt
    check
    [ "${status}" -eq 0 ]
    [[ "${output}" == *"nothing under core/, tools/ or schemas/"* ]]
}

@test "931: a file moved out of core/ needs an entry" {
    mkdir -p tests
    git mv core/old.cpp tests/old.cpp
    git commit -q -m move
    check
    [ "${status}" -eq 1 ]
    [[ "${output}" == *"  core/old.cpp"* ]]
}

@test "931: the label passes, and is read from the pull request" {
    LABELS='documentation\nno-changelog\n'
    commit core/a.cpp
    check
    [ "${status}" -eq 0 ]
    [[ "${output}" == *"has the no-changelog label"* ]]
    grep -Fxq "api repos/anolishq/anolis/pulls/12 --jq .labels[].name" "${GH_LOG}"
}

@test "931: a label that only contains the name does not pass" {
    LABELS='no-changelog-yet\nneeds no-changelog\n'
    commit core/a.cpp
    check
    [ "${status}" -eq 1 ]
}

@test "931: labels that cannot be read fail the check and say so" {
    export GH_FAILS=1
    commit core/a.cpp
    check
    [ "${status}" -eq 1 ]
    [[ "${output}" == *"Could not read the labels of #12"* ]]
}

@test "931: a pull request opened by Renovate passes" {
    PR_AUTHOR="renovate[bot]"
    commit core/a.cpp
    check
    [ "${status}" -eq 0 ]
    [[ "${output}" == *"Renovate opened this pull request"* ]]
}

@test "931: a login that only looks like Renovate's does not pass" {
    commit core/a.cpp
    check
    [ "${status}" -eq 1 ]
    local author
    for author in renovate renovate-bot renovateb app/renovate; do
        PR_AUTHOR="${author}" run bash "${SCRIPT}"
        [ "${status}" -eq 1 ]
    done
}

@test "931: a checkout with no parent commit fails" {
    commit core/a.cpp
    git clone -q --depth 1 --branch change "file://${PWD}" "${BATS_TEST_TMPDIR}/shallow"
    cd "${BATS_TEST_TMPDIR}/shallow"
    run bash "${SCRIPT}"
    [ "${status}" -ne 0 ]
    [[ "${output}" != *"No changelog entry needed"* ]]
}

@test "931: a missing author or number stops the check" {
    commit core/a.cpp
    PR_AUTHOR="" run bash "${SCRIPT}"
    [ "${status}" -ne 0 ]
    [[ "${output}" == *"PR_AUTHOR is required"* ]]
    PR_NUMBER="" run bash "${SCRIPT}"
    [ "${status}" -ne 0 ]
    [[ "${output}" == *"PR_NUMBER is required"* ]]
}
