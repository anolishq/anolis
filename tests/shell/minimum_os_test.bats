#!/usr/bin/env bats
# #836: a release binary must not need a newer system than the docs name.

ROOT="${BATS_TEST_DIRNAME}/../.."
SCRIPT="${ROOT}/.ci/check-minimum-os.sh"

# A readelf that prints the given version names, as `Name: X  Flags: none`.
_needs() {
    mkdir -p "${BATS_TEST_TMPDIR}/bin"
    {
        printf '#!/bin/sh\n'
        local v
        for v in "$@"; do printf "echo '  0x0010:   Name: %s  Flags: none  Version: 5'\n" "${v}"; done
    } > "${BATS_TEST_TMPDIR}/bin/readelf"
    chmod +x "${BATS_TEST_TMPDIR}/bin/readelf"
    : > "${BATS_TEST_TMPDIR}/binary"
    PATH="${BATS_TEST_TMPDIR}/bin:${PATH}" run bash "${SCRIPT}" "${BATS_TEST_TMPDIR}/binary"
}

@test "836: a binary within the documented minimum passes" {
    _needs GLIBC_2.4 GLIBC_2.38 GLIBCXX_3.4 GLIBCXX_3.4.9 GLIBCXX_3.4.32
    [ "$status" -eq 0 ]
}

@test "836: a binary that needs a newer glibc or libstdc++ fails and names it" {
    _needs GLIBC_2.4 GLIBC_2.39 GLIBCXX_3.4.32
    [ "$status" -eq 1 ]
    [[ "${output}" == *"needs GLIBC_2.39"* ]] || false
    _needs GLIBC_2.38 GLIBCXX_3.4.9 GLIBCXX_3.4.33
    [ "$status" -eq 1 ]
    [[ "${output}" == *"needs GLIBCXX_3.4.33"* ]] || false
}

@test "836: a binary with no versions to read fails" {
    _needs
    [ "$status" -eq 1 ]
    [[ "${output}" == *"found no GLIBC version"* ]] || false
    _needs GLIBC_2.38
    [ "$status" -eq 1 ]
    [[ "${output}" == *"found no GLIBCXX version"* ]] || false
}

@test "836: the docs name the minimum the check holds" {
    local glibc glibcxx doc
    glibc=$(sed -nE 's/^MAX_GLIBC=([0-9.]+).*/\1/p' "${SCRIPT}")
    glibcxx=$(sed -nE 's/^MAX_GLIBCXX=([0-9.]+).*/\1/p' "${SCRIPT}")
    [ -n "${glibc}" ] && [ -n "${glibcxx}" ]
    for doc in README.md docs/quickstart-simulator.md docs/deploy/install-sh.md; do
        tr '\n' ' ' < "${ROOT}/${doc}" | grep -qF "glibc ${glibc}"
    done
    grep -qF "GLIBCXX_${glibcxx}" "${ROOT}/docs/deploy/install-sh.md"
}

@test "836: CI and the release run the check on every binary they ship" {
    [ "$(grep -c '\.ci/check-minimum-os\.sh "\${BINARY}"' "${ROOT}/.github/workflows/release.yml")" -eq 2 ]
    [ "$(grep -c '\.ci/check-minimum-os\.sh "\${BINARY}"' "${ROOT}/.github/workflows/ci.yml")" -eq 1 ]
}
