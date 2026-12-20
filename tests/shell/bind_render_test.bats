#!/usr/bin/env bats
# #525: how a project's http.bind is rendered into a bundle. By default a
# loopback bind is opened to the network with auth on, however it is written;
# `network: loopback` in machine-profile.yaml keeps it. Runs do_stage with the
# downloads mocked, as stage_test.bats does.

INSTALL_SH="${BATS_TEST_DIRNAME}/../../tools/install.sh"
PROJECT="${BATS_TEST_DIRNAME}/fixtures/stage-project"

setup() {
    export ANOLIS_INSTALL_SH_NO_MAIN=1
    source "${INSTALL_SH}"
    set +u  # errexit+pipefail stay on so a non-final assertion fails the test (anolishq/anolis#207)
    TMP="${BATS_TEST_TMPDIR}"
    TARGET_ARCH="x86_64"
    PREFIX="/opt/anolis"
    GITHUB_TOKEN=""
    _stage_fetch() {
        local asset="$3" dir="$4" t name=anolis-runtime
        if [[ "${asset}" == install.sh ]]; then
            printf '#!/bin/bash\n' > "${dir}/install.sh"
            return
        fi
        [[ "${asset}" =~ ^anolis-provider-([a-z]+)- ]] && name="anolis-provider-${BASH_REMATCH[1]}"
        t=$(mktemp -d -p "${TMP}"); mkdir -p "${t}/bin"; printf 'bin' > "${t}/bin/${name}"
        tar -czf "${dir}/${asset}" -C "${t}" bin
    }
}

teardown() {
    rm -rf "${STAGE_TMP:-}"
}

# _stage <http block> [machine-profile line]: stage a project whose configs hold
# that block. Sets OUT_CFG to the bundle's config/runtime.yaml on success.
_stage() {
    local root; root=$(mktemp -d -p "${TMP}")
    cp -r "${PROJECT}" "${root}/stage-project"
    local f
    for f in "${root}"/stage-project/config/anolis-runtime.*.yaml; do
        sed -i '/^server:/,/^  bind:/d' "${f}"
        printf '%s\n' "$1" >> "${f}"
    done
    [[ -z "${2:-}" ]] || printf '%s\n' "$2" >> "${root}/stage-project/machine-profile.yaml"
    PROJECT_DIR="${root}/stage-project"
    STAGE_DIR="${root}/out"
    run do_stage
    OUT_CFG="${root}/x/config/runtime.yaml"
    OUT_VARIANT="${root}/x/projects/stage-project/config/anolis-runtime.telemetry.yaml"
    [ "$status" -eq 0 ] || return 0
    mkdir -p "${root}/x"
    tar -xzf "${root}"/out/*.tar.gz -C "${root}/x" --strip-components=1
}

# _http <file> <key>: the value a YAML parser reads, as JSON.
_http() {
    python3 -c 'import json, sys, yaml
print(json.dumps((yaml.safe_load(open(sys.argv[1])).get("http") or {}).get(sys.argv[2])))' "$1" "$2"
}

@test "525: every spelling of a loopback bind is opened with auth on" {
    for bind in '127.0.0.1' '"127.0.0.1"' "'127.0.0.1'" '127.0.0.1  # on the device' 'localhost' '"::1"' '127.0.1.1'; do
        _stage "http:
  port: 8080
  bind: ${bind}"
        [ "$status" -eq 0 ]
        for f in "${OUT_CFG}" "${OUT_VARIANT}"; do
            [ "$(_http "${f}" bind)" = '"0.0.0.0"' ]
            [ "$(_http "${f}" auth_enabled)" = 'true' ]
            [ "$(_http "${f}" port)" = '8080' ]
        done
    done
}

@test "525: network: loopback keeps the bind and the auth setting as written" {
    for bind in '127.0.0.1' '"127.0.0.1"' 'localhost  # here only'; do
        _stage "http:
  bind: ${bind}
  auth_enabled: false" "network: loopback"
        [ "$status" -eq 0 ]
        grep -qxF "  bind: ${bind}" "${OUT_CFG}"
        grep -qxF "  bind: ${bind}" "${OUT_VARIANT}"
        [ "$(_http "${OUT_CFG}" auth_enabled)" = 'false' ]
    done
}

@test "525: network: lan is the default, and any other value is refused" {
    _stage $'http:\n  bind: 127.0.0.1' "network: lan"
    [ "$status" -eq 0 ]
    [ "$(_http "${OUT_CFG}" bind)" = '"0.0.0.0"' ]
    _stage $'http:\n  bind: 127.0.0.1' "network: private"
    [ "$status" -ne 0 ]
    [[ "${output}" == *"network"*"'private'"* ]]
}

@test "525: network: loopback refuses a config that binds the network" {
    _stage $'http:\n  bind: 0.0.0.0\n  auth_enabled: true' "network: loopback"
    [ "$status" -ne 0 ]
    [[ "${output}" == *"0.0.0.0"*"network: loopback"* ]]
}

@test "525: auth turned off is turned on when the renderer opens the bind" {
    for off in 'auth_enabled: false' 'auth_enabled: "no"' $'auth_enabled: false\n  allow_insecure_bind: true'; do
        _stage $'http:\n  bind: 127.0.0.1\n  '"${off}"
        [ "$status" -eq 0 ]
        [[ "${output}" == *"auth_enabled"* ]]
        [ "$(_http "${OUT_CFG}" bind)" = '"0.0.0.0"' ]
        [ "$(_http "${OUT_CFG}" auth_enabled)" = 'true' ]
        [[ "$(_http "${OUT_CFG}" allow_insecure_bind)" =~ ^(null|false)$ ]]
    done
}

@test "525: an auth_enabled outside http does not count as the API's" {
    _stage $'other:\n  auth_enabled: true\nhttp:\n  bind: 127.0.0.1'
    [ "$status" -eq 0 ]
    [ "$(_http "${OUT_CFG}" auth_enabled)" = 'true' ]
}

@test "525: a bind outside http is left alone" {
    _stage $'http:\n  port: 8080\nother:\n  bind: 127.0.0.1'
    [ "$status" -eq 0 ]
    grep -qxF '  bind: 127.0.0.1' "${OUT_CFG}"
    [ "$(_http "${OUT_CFG}" bind)" = 'null' ]
}

@test "525: an author's own network bind is kept, and refused without auth" {
    _stage $'http:\n  bind: 192.168.1.5\n  auth_enabled: true'
    [ "$status" -eq 0 ]
    [ "$(_http "${OUT_CFG}" bind)" = '"192.168.1.5"' ]
    _stage $'http:\n  bind: 192.168.1.5\n  auth_enabled: false'
    [ "$status" -ne 0 ]
    [[ "${output}" == *"non-loopback but authentication is disabled"* ]]
    [ -z "$(ls "${STAGE_DIR}" 2>/dev/null)" ]
}

@test "525: a bind the renderer cannot rewrite is refused, not shipped as it was" {
    _stage $'http:\n  bind: &b 127.0.0.1\nother: *b'
    [ "$status" -ne 0 ]
    [[ "${output}" == *"http.bind"* ]]
}

@test "525: the summary says who can reach the API" {
    PREFIX="${TMP}/prefix"; mkdir -p "${PREFIX}/config" "${PREFIX}/projects/rig"
    INSTALLED_PROFILE=rig; ARCH=x86_64
    printf 'http:\n  bind: 0.0.0.0\n  auth_enabled: true\n' > "${PREFIX}/config/runtime.yaml"
    run phase_summary
    [[ "${output}" == *"reachable from the network, with the API token"*"'0.0.0.0'"* ]]
    [[ "${output}" != *"network: loopback"* ]]
    printf 'http:\n  bind: 0.0.0.0\n  allow_insecure_bind: true\n' > "${PREFIX}/config/runtime.yaml"
    run phase_summary
    [[ "${output}" == *"reachable from the network WITHOUT a token"* ]]
    ARCH=arm64
    printf 'http:\n  bind: localhost\n' > "${PREFIX}/config/runtime.yaml"
    run phase_summary
    [[ "${output}" == *"this machine only"* ]]
    [[ "${output}" != *"Access:"* ]]
    printf 'http:\n  enabled: false\n  bind: 0.0.0.0\n' > "${PREFIX}/config/runtime.yaml"
    run phase_summary
    [[ "${output}" == *"off (http.enabled is false)"* ]]
    [[ "${output}" != *"reachable"* ]]
    [[ "${output}" != *"Access:"* ]]
}

@test "525: the summary says why a project that asks for loopback is on the network" {
    PREFIX="${TMP}/prefix"; mkdir -p "${PREFIX}/config" "${PREFIX}/projects/rig"
    INSTALLED_PROFILE=rig; ARCH=x86_64
    printf 'http:\n  bind: 0.0.0.0\n  auth_enabled: true\n' > "${PREFIX}/config/runtime.yaml"
    for line in 'network: loopback' 'network: "loopback"' '"network": loopback'; do
        printf '%s\n' "${line}" > "${PREFIX}/projects/rig/machine-profile.yaml"
        RUNTIME_CONFIG_KEPT=1
        run phase_summary
        [[ "${output}" == *"kept its earlier runtime.yaml"*"--replace-config"* ]]
        # Not kept: the bundle itself opened the bind, so installing it again would too.
        RUNTIME_CONFIG_KEPT=0
        run phase_summary
        [[ "${output}" == *"bundle was made by an install.sh older than the key"*"Make the bundle again"* ]]
        [[ "${output}" != *"kept its earlier"* ]]
    done
}

@test "525: only a kept runtime.yaml counts as kept" {
    PREFIX="${TMP}/prefix"; mkdir -p "${PREFIX}/config"
    _stage $'http:\n  bind: 127.0.0.1'
    BUNDLE_DIR=$(dirname "$(dirname "${OUT_CFG}")")
    INSTALLED_PROFILE=stage-project
    chown() { :; }
    phase_config_runtime
    [ "${RUNTIME_CONFIG_KEPT}" -eq 0 ]
    phase_config_runtime
    [ "${RUNTIME_CONFIG_KEPT}" -eq 1 ]
    REPLACE_CONFIG=1
    phase_config_runtime
    [ "${RUNTIME_CONFIG_KEPT}" -eq 0 ]
}

@test "525: --project renders as --stage does" {
    _stage $'http:\n  bind: localhost' "network: loopback"
    ARCH=x86_64; LOCAL_PATH=""
    phase_prepare_bundle
    grep -qxF '  bind: localhost' "${BUNDLE_DIR}/config/runtime.yaml"
    rm -rf "${BUNDLE_DIR}"; trap - EXIT
}

@test "525: the edit keeps the block's own indent, and leaves a lookalike name alone" {
    _stage $'http:\n    port: 8080\n    bind: 127.0.0.1'
    [ "$status" -eq 0 ]
    grep -qxF '    auth_enabled: true' "${OUT_CFG}"
    [ "$(_http "${OUT_CFG}" port)" = '8080' ]
    for name in 127.example.net 127.0.0.1.example.net; do
        _stage "http:
  bind: ${name}
  auth_enabled: true"
        [ "$status" -eq 0 ]
        [ "$(_http "${OUT_CFG}" bind)" = "\"${name}\"" ]
    done
}

@test "525: a variant nobody picked is checked too, and an odd auth value becomes true" {
    local f="${TMP}/p/stage-project/config"
    mkdir -p "${TMP}/p"; cp -r "${PROJECT}" "${TMP}/p/stage-project"
    printf 'http:\n  bind: 0.0.0.0\n' >> "${f}/anolis-runtime.telemetry.yaml"
    PROJECT_DIR="${TMP}/p/stage-project"; STAGE_DIR="${TMP}/p/out"
    run do_stage
    [ "$status" -ne 0 ]
    [[ "${output}" == *"anolis-runtime.telemetry.yaml"* ]]
    _stage $'http:\n  bind: 127.0.0.1\n  auth_enabled: [true]'
    [ "$status" -eq 0 ]
    [[ "${output}" == *"http.auth_enabled set to true"* ]]
    [ "$(_http "${OUT_CFG}" auth_enabled)" = 'true' ]
}

@test "525: a provider config's http block is not the runtime's" {
    mkdir -p "${TMP}/p"; cp -r "${PROJECT}" "${TMP}/p/stage-project"
    printf 'http:\n  bind: localhost\n' >> "${TMP}/p/stage-project/config/provider-foo.yaml"
    PROJECT_DIR="${TMP}/p/stage-project"; STAGE_DIR="${TMP}/p/out"
    run do_stage
    [ "$status" -eq 0 ]
    mkdir "${TMP}/x"; tar -xzf "${STAGE_DIR}"/*.tar.gz -C "${TMP}/x" --strip-components=1
    grep -qxF '  bind: localhost' "${TMP}/x/projects/stage-project/config/provider-foo.yaml"
    ! grep -q auth_enabled "${TMP}/x/projects/stage-project/config/provider-foo.yaml"
}
