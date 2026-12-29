#!/usr/bin/env bats
# #1085: .ci/fetch-provider-sim.sh blames the pin only when the release is
# missing, and retries a download that fails. gh and sleep are stubs on PATH.

SCRIPT="${BATS_TEST_DIRNAME}/../../.ci/fetch-provider-sim.sh"
TARBALL=anolis-provider-sim-9.9.9-linux-x86_64.tar.gz

setup() {
    export CALLS="${BATS_TEST_TMPDIR}/calls"
    export RELEASE="${BATS_TEST_TMPDIR}/release"
    export TARBALL
    # How many downloads fail before one succeeds, what gh says when one does,
    # and what the release lookup answers: an HTTP status, or "down".
    export DOWNLOAD_FAILURES=0
    export DOWNLOAD_ERROR="read: connection reset by peer"
    export LOOKUP="200 OK"
    DIR="${BATS_TEST_TMPDIR}/sim"
    : > "${CALLS}"

    mkdir -p "${RELEASE}" "${BATS_TEST_TMPDIR}/tree/bin" "${BATS_TEST_TMPDIR}/stubs"
    printf '#!/bin/sh\necho sim\n' > "${BATS_TEST_TMPDIR}/tree/bin/anolis-provider-sim"
    chmod +x "${BATS_TEST_TMPDIR}/tree/bin/anolis-provider-sim"
    tar -czf "${RELEASE}/${TARBALL}" -C "${BATS_TEST_TMPDIR}/tree" bin
    (cd "${RELEASE}" && sha256sum "${TARBALL}" > SHA256SUMS)

    export PIN_FILE="${BATS_TEST_TMPDIR}/pins.yml"
    printf 'provider_sim:\n  repository: example/sim\n  ref: v9.9.9\n' > "${PIN_FILE}"

    cat > "${BATS_TEST_TMPDIR}/stubs/sleep" <<'EOF'
#!/bin/sh
echo "sleep $*" >> "${CALLS}"
EOF
    # As gh 2.106.1 does: a download refuses a file that is already there unless
    # it is told to --clobber, and leaves what it had written when it fails; api
    # prints the status line on stdout, or nothing when there was no response.
    cat > "${BATS_TEST_TMPDIR}/stubs/gh" <<'EOF'
#!/usr/bin/env bash
echo "gh $*" >> "${CALLS}"
case "$1 $2" in
    "release download")
        [[ "$3 $4 $5 $6" == "v9.9.9 -R example/sim -D" ]] || exit 99
        dir="$7"
        if [[ "$*" != *--clobber* && -e "${dir}/${TARBALL}" ]]; then
            echo "${dir}/${TARBALL} already exists" >&2
            exit 1
        fi
        if [[ $(grep -c '^gh release download' "${CALLS}") -le ${DOWNLOAD_FAILURES} ]]; then
            head -c 20 "${RELEASE}/${TARBALL}" > "${dir}/${TARBALL}"
            echo "${DOWNLOAD_ERROR}" >&2
            exit 1
        fi
        cp "${RELEASE}"/* "${dir}/"
        echo "download chatter"
        ;;
    "api "*)
        [[ "${*: -1}" == repos/example/sim/releases/tags/v9.9.9 ]] || exit 99
        if [[ "${LOOKUP}" == down ]]; then
            echo "error connecting to api.github.com" >&2
            exit 1
        fi
        printf 'HTTP/2.0 %s\nContent-Type: application/json\r\n\r\n' "${LOOKUP}"
        [[ "${LOOKUP}" == 200* ]] || { echo "gh: HTTP ${LOOKUP%% *}" >&2; exit 1; }
        ;;
    *) exit 99 ;;
esac
EOF
    chmod +x "${BATS_TEST_TMPDIR}/stubs/gh" "${BATS_TEST_TMPDIR}/stubs/sleep"
    PATH="${BATS_TEST_TMPDIR}/stubs:${PATH}"
}

# Runs the script with its stdout in $output and its stderr in $err.
_fetch() {
    run bash -c '"$@" 2> "${BATS_TEST_TMPDIR}/err"' _ bash "${SCRIPT}" "${DIR}"
    err=$(cat "${BATS_TEST_TMPDIR}/err")
}

_downloads() { grep -c '^gh release download' "${CALLS}"; }

@test "1085: a download that works is made once, and only the path is on stdout" {
    _fetch
    [ "$status" -eq 0 ]
    [ "$output" = "${DIR}/bin/anolis-provider-sim" ]
    [ "$(_downloads)" -eq 1 ]
    [ "$(wc -l < "${CALLS}")" -eq 1 ]
}

@test "1085: a missing release names the pin, and is not retried" {
    DOWNLOAD_FAILURES=99 DOWNLOAD_ERROR="release not found" LOOKUP="404 Not Found"
    _fetch
    [ "$status" -eq 1 ]
    [ -z "$output" ]
    [[ "$err" == *"::error::No release v9.9.9 in example/sim; the provider_sim pin in .ci/dependency-pins.yml must name a release tag"* ]] || false
    [ "$(_downloads)" -eq 1 ]
}

@test "1085: a download that keeps failing is reported as that, not as a missing release" {
    DOWNLOAD_FAILURES=99
    _fetch
    [ "$status" -eq 1 ]
    [ -z "$output" ]
    [[ "$err" == *"connection reset by peer"* ]] || false
    [[ "$err" == *"::error::Could not download release v9.9.9 of example/sim"* ]] || false
    [[ "$err" != *"No release"* ]] || false
    [ "$(_downloads)" -eq 3 ]
    # It waits between attempts, and not after the last.
    [ "$(grep '^sleep' "${CALLS}")" = $'sleep 5\nsleep 10' ]
}

# gh says "release not found" for a release that exists when its request for the
# published release fails and its request for a draft of that name finds none.
@test "1085: a lookup that fails is not taken for a missing release" {
    local lookup
    for lookup in down "500 Internal Server Error" "403 Forbidden" "200 OK"; do
        : > "${CALLS}"
        rm -rf "${DIR}"
        DOWNLOAD_FAILURES=99 DOWNLOAD_ERROR="release not found" LOOKUP="${lookup}"
        _fetch
        [ "$status" -eq 1 ]
        [[ "$err" == *"::error::Could not download"* ]] || false
        [[ "$err" != *"No release"* ]] || false
        [ "$(_downloads)" -eq 3 ]
    done
}

@test "1085: a retry replaces the partial download the failed attempt left" {
    DOWNLOAD_FAILURES=2
    _fetch
    [ "$status" -eq 0 ]
    [ "$output" = "${DIR}/bin/anolis-provider-sim" ]
    [ "$(_downloads)" -eq 3 ]
    cmp "${RELEASE}/${TARBALL}" "${DIR}/${TARBALL}"
}

@test "1085: a tarball that does not match SHA256SUMS still fails, unextracted" {
    printf 'x' >> "${RELEASE}/${TARBALL}"
    _fetch
    [ "$status" -ne 0 ]
    [ -z "$output" ]
    [ ! -e "${DIR}/bin" ]
}
