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

OK="GLIBC_2.38 GLIBCXX_3.4.32 CXXABI_1.3.13 GCC_4.5.0"

@test "836: a binary within the documented minimum passes" {
    _needs GLIBC_2.4 GLIBC_2.38 GLIBCXX_3.4 GLIBCXX_3.4.9 GLIBCXX_3.4.32 CXXABI_1.3.9 CXXABI_1.3.13 GCC_3.0 GCC_4.5.0 GLIBC_ABI_DT_RELR
    [ "$status" -eq 0 ]
    # Compared as versions, not as text.
    _needs GLIBC_2.9 GLIBCXX_3.4.9 CXXABI_1.3.9 GCC_4.5.0
    [ "$status" -eq 0 ]
}

@test "836: a binary that needs something newer fails and names it" {
    local v
    for v in GLIBC_2.39 GLIBC_2.100 GLIBCXX_3.4.33 CXXABI_1.3.15 GCC_14.0.0 GLIBC_PRIVATE GLIBC_ABI_GNU2_TLS; do
        _needs ${OK} "${v}"
        [ "$status" -eq 1 ]
        [[ "${output}" == *"needs ${v}"* ]] || false
    done
}

@test "836: a binary with no versions to read fails" {
    local gone
    for gone in ${OK}; do
        _needs ${OK/${gone}/}
        [ "$status" -eq 1 ]
        [[ "${output}" == *"found no ${gone%%_*} version"* ]] || false
    done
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

# A release image that CI does not build on would fail only after the tag.
@test "836, 97: CI checks the binary each release job ships, on the image that builds it" {
    python3 - "${ROOT}/.github/workflows" <<'PY'
import pathlib, sys, yaml

d = pathlib.Path(sys.argv[1])
CALLS = ['.ci/check-minimum-os.sh "${BINARY}"', '.ci/check-hardening.sh "${BINARY}"']


def checks(job):
    return all(
        any(
            call in [line.strip() for line in s.get("run", "").splitlines()]
            and "tar -czf" in s["run"].split(call, 1)[1]
            and not s.get("continue-on-error")
            for s in job["steps"]
        )
        for call in CALLS
    )


release = yaml.safe_load((d / "release.yml").read_text())["jobs"]
built = {n.removeprefix("release-"): j for n, j in release.items() if n.startswith("release-linux-")}
assert len(built) == 2, built.keys()
core = yaml.safe_load((d / "ci.yml").read_text())["jobs"]["core-build-test"]
lanes = {m["platform"]: m["os"] for m in core["strategy"]["matrix"]["include"] if "platform" in m}
assert checks(core), "ci.yml does not check the binary"
for platform, job in built.items():
    assert checks(job), f"release.yml does not check {platform}"
    assert job["runs-on"] == lanes[platform], f"{platform}: {job['runs-on']} in release.yml, {lanes[platform]} in ci.yml"
PY
}
